#ifndef NATIVE_LIGHT_SAMPLING_HLSLI
#define NATIVE_LIGHT_SAMPLING_HLSLI
#include "Common/NativeLightCone.hlsli"

static const uint NativeLightInvalid = 0xffffffffu;
static const float NativeProbabilityFloor = 1.0f / 256.0f;

// Mirrors LightHierarchy::Node. Two independent structured buffers retain
// prepared and dynamic topology; leaves address the paired emitter array.
struct NativeLightHierarchyNode
{
	float3 lower;
	float radius;
	float3 upper;
	float strength;
	uint left, right, inventoryIndex, sourceSlot;
};

struct NativeLightSample
{
	uint index;
	float probability;
};

float NativeHierarchyImportance(NativeLightHierarchyNode node, float3 receiver, float reach)
{
	float3 delta = max(max(node.lower - receiver, receiver - node.upper), 0.0f);
	float d2 = dot(delta, delta);
	float radius = node.radius * reach;
	return d2 < radius * radius && node.strength > 0.0f ? max(node.strength / max(d2, 1.0f), 1e-30f) : 0.0f;
}

float NativeBranchProbability(float a, float b)
{
	if (a <= 0.0f)
		return 0.0f;
	if (b <= 0.0f)
		return 1.0f;
	float scale = max(a, b);
	a /= scale;
	b /= scale;
	return clamp(a / (a + b), NativeProbabilityFloor, 1.0f - NativeProbabilityFloor);
}

bool NativeChooseBranch(float a, float b, inout float u, inout float pdf, out bool chooseLeft)
{
	chooseLeft = false;
	if (a <= 0.0f && b <= 0.0f)
		return false;
	float p = NativeBranchProbability(a, b);
	chooseLeft = u < p;
	float conditional = chooseLeft ? p : 1.0f - p;
	if (conditional <= 0.0f)
		return false;
	pdf *= conditional;
	u = min(chooseLeft ? u / conditional : (u - p) / conditional, 0.99999994f);
	return pdf > 0.0f && isfinite(pdf);
}

NativeLightSample NativeSelectSubtree(StructuredBuffer<NativeLightHierarchyNode> nodes,
	uint count, float3 receiver, float reach, float u, float pdf)
{
	NativeLightSample result = { NativeLightInvalid, 0.0f };
	uint index = 0u;
	// Median-built binary tree is shallow even for the full native inventory.
	[loop] for (uint depth = 0u; depth < 32u && index < count; ++depth) {
		NativeLightHierarchyNode node = nodes[index];
		if (node.left == NativeLightInvalid) {
			result.index = node.inventoryIndex;
			result.probability = pdf;
			return result;
		}
		if (node.left >= count || node.right >= count)
			return result;
		float left = NativeHierarchyImportance(nodes[node.left], receiver, reach);
		float right = NativeHierarchyImportance(nodes[node.right], receiver, reach);
		bool chooseLeft;
		if (!NativeChooseBranch(left, right, u, pdf, chooseLeft))
			return result;
		index = chooseLeft ? node.left : node.right;
	}
	return result;
}

NativeLightSample NativeSampleLight(StructuredBuffer<NativeLightHierarchyNode> prepared, uint preparedCount,
	StructuredBuffer<NativeLightHierarchyNode> moving, uint movingCount, float3 receiver, float reach, float u)
{
	NativeLightSample result = { NativeLightInvalid, 0.0f };
	float a = 0.0f, b = 0.0f;
	if (preparedCount != 0u)
		a = NativeHierarchyImportance(prepared[0], receiver, reach);
	if (movingCount != 0u)
		b = NativeHierarchyImportance(moving[0], receiver, reach);
	u = clamp(u, 0.0f, 0.99999994f);
	float pdf = 1.0f;
	bool choosePrepared;
	if (!NativeChooseBranch(a, b, u, pdf, choosePrepared))
		return result;
	if (choosePrepared)
		return NativeSelectSubtree(prepared, preparedCount, receiver, reach, u, pdf);
	return NativeSelectSubtree(moving, movingCount, receiver, reach, u, pdf);
}

uint NativeShadowHash(uint x)
{
	x ^= x >> 16u;
	x *= 0x7feb352du;
	x ^= x >> 15u;
	x *= 0x846ca68bu;
	return x ^ (x >> 16u);
}

float NativeShadowRandom(uint2 pixel, uint frame, uint sample, uint dimension)
{
	uint seed = NativeShadowHash(pixel.x * 0x9e3779b9u ^ pixel.y * 0x85ebca6bu ^
		frame * 0xc2b2ae35u ^ sample * 0x27d4eb2fu ^ dimension * 0x165667b1u);
	return min((float(seed >> 8u) + 0.5f) / 16777216.0f, 0.99999994f);
}

float NativeLightInfluence(float4 positionRadius, float4 emission, float4 cone, float3 receiver, float3 normal, float reach)
{
	float3 delta = positionRadius.xyz - receiver;
	float d2 = dot(delta, delta);
	float radius = positionRadius.w * reach;
	if (d2 <= 1e-8f || d2 >= radius * radius || emission.x <= 0.0f)
		return 0.0f;
	float d = sqrt(d2);
	float fade = saturate((radius - d) / max(radius * 0.5f, 1e-4f));
	float facing = saturate(dot(normal, delta / d));
	return emission.x * fade * facing * NativeConeFalloff(cone, delta) / max(d2 + emission.y, 1.0f);
}

float3 NativeSampleEmitter(float3 receiver, float3 emitter, float sourceRadius, float2 random)
{
	float3 delta = emitter - receiver;
	float distance = length(delta);
	if (distance <= 1e-6f || sourceRadius <= 0.0f)
		return emitter;
	float3 direction = delta / distance;
	float3 tangent = normalize(cross(abs(direction.z) < 0.9f ? float3(0, 0, 1) : float3(0, 1, 0), direction));
	float3 bitangent = cross(direction, tangent);
	float angle = random.y * 6.28318530718f;
	float spread = min(sourceRadius, distance * 0.5f) * sqrt(saturate(random.x));
	return emitter + spread * (cos(angle) * tangent + sin(angle) * bitangent);
}

// Self-normalized importance estimator. Scaling by the largest accepted
// weight avoids overflowing sums for strongly unequal selection PDFs.
struct NativeShadowEstimator
{
	float numerator, denominator, logScale;
	uint count;
};

bool NativeAccumulateSample(inout NativeShadowEstimator estimate, float weight, float probability, float visibility)
{
	if (!isfinite(weight) || !isfinite(probability) || !isfinite(visibility) || weight < 0.0f || probability <= 0.0f)
		return false;
	if (weight == 0.0f)
		return true;
	float logWeight = log2(weight) - log2(probability);
	if (!isfinite(logWeight))
		return false;
	if (estimate.count == 0u)
		estimate.logScale = logWeight;
	else if (logWeight > estimate.logScale) {
		float factor = exp2(estimate.logScale - logWeight);
		estimate.numerator *= factor;
		estimate.denominator *= factor;
		estimate.logScale = logWeight;
	}
	float scaled = exp2(logWeight - estimate.logScale);
	estimate.numerator += scaled * saturate(visibility);
	estimate.denominator += scaled;
	++estimate.count;
	return true;
}

bool NativeResolveEstimate(NativeShadowEstimator estimate, out float visibility)
{
	visibility = 1.0f;
	if (estimate.count == 0u || estimate.denominator <= 0.0f)
		return false;
	visibility = saturate(estimate.numerator / estimate.denominator);
	return isfinite(visibility);
}
#endif
