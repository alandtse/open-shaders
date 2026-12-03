#include "Common/NativeRayVisibility.hlsli"
#include "Common/NativeClusterLayout.hlsli"
#include "Common/PointLightFlags.hlsli"
RaytracingAccelerationStructure Scene : register(t0);
Texture2D<float> RasterDepth : register(t1);
StructuredBuffer<float4> Lights : register(t2);
Texture2D<uint> ClusterWords : register(t3);
RWTexture2D<float2> RawMask : register(u0);
#ifdef NATIVE_LIGHT_SLICES
// Full-density visibility words, using the same receiver coordinates as RawMask.
RWTexture2DArray<uint> LightMask : register(u1);
#endif
cbuffer ShadowInputs : register(b0)
{
	row_major float4x4 InverseProjection;
	row_major float4x4 InverseView;
	float4 PositionAdjust;
	uint2 Size;
	uint LightCount;
	uint FrameIndex;
	uint2 PhysicalSize;
	uint LightSlotCount;
	float ShadowReach;
	float NearExclusionRadius;
	uint NativeOverdrive;
	uint UnifiedSurface;
};
static const uint LightStride = 5u;
#include "Common/NativeLightCone.hlsli"
#include "Common/NativeShadowRT.hlsli"
#ifndef NATIVE_RT_QUALITY
#	define NATIVE_RT_QUALITY 2
#endif
static const uint QualityMode = NATIVE_RT_QUALITY;
float GetReach() { return ShadowReach > 0.0f ? ShadowReach : (QualityMode == kShadowQualityOffloading ? 1.0f : kRayTracedReach); }
static const float FadeRange = QualityMode == kShadowQualityOffloading ? kOffloadingFadeRange : kRayTracedFade;
bool ReadReceiver(uint2 packed, out uint2 p, out float3 world, out float receiverDistance)
{
	p = 0;
	world = 0;
	receiverDistance = 0;
	if (any(packed >= PhysicalSize))
		return false;
	const uint2 logicalSize = uint2(ShadowLogicalExtent(Size.x, QualityMode), ShadowLogicalExtent(Size.y, QualityMode));
	if (any(packed >= logicalSize))
		return false;
	p = uint2(ShadowRenderCoordinate(packed.x, Size.x, QualityMode),
		ShadowRenderCoordinate(packed.y, Size.y, QualityMode));
	float z = RasterDepth.Load(int3(p, 0));
	if (!isfinite(z) || z <= 0 || z >= 1)
		return false;
	float2 clip = 2.0f * (float2(p) + 0.5f) / float2(Size) - 1.0f;
	clip.y = -clip.y;
	float4 v = mul(InverseProjection, float4(clip, z, 1));
	if (!all(isfinite(v)) || abs(v.w) < 1e-8f)
		return false;
	float4 w = mul(InverseView, float4(v.xyz / v.w, 1));
	if (!all(isfinite(w)) || abs(w.w) < 1e-8f)
		return false;
	world = w.xyz / w.w + PositionAdjust.xyz;
	receiverDistance = length(mul((float3x3)InverseView, v.xyz / v.w));
	return isfinite(receiverDistance) && receiverDistance > 0.0f;
}

bool NativeSurfaceEmitterOccluded(float3 receiver, float3 direction, float distance, float exclusionRadius)
{
	RayDesc ray;
	ray.Origin = receiver + direction * kNativeRayMinDistance;
	ray.Direction = direction;
	ray.TMin = kNativeRayMinDistance;
	const float fullTMax = min(distance - kNativeRayMinDistance, kNativeRayMaxDistance);
	const float staticTMax = min(fullTMax, distance - exclusionRadius - kNativeRayMinDistance);
	ray.TMax = UnifiedSurface != 0u ? fullTMax : staticTMax;
	if (ray.TMax <= ray.TMin)
		return false;
	if (UnifiedSurface == 0u || staticTMax >= fullTMax)
		return IntersectsNativeScene(Scene, ray);

	// Static instances are forced non-opaque in the unified TLAS. Their
	// candidates are committed only before the exclusion boundary. Dynamic
	// triangles are opaque and can terminate traversal across the full ray.
	RayQuery<RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> query;
	query.TraceRayInline(Scene, RAY_FLAG_NONE, 0xff, ray);
	while (query.Proceed()) {
		if (query.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE &&
			staticTMax > ray.TMin && query.CandidateTriangleRayT() <= staticTMax)
			query.CommitNonOpaqueTriangleHit();
	}
	return query.CommittedStatus() == COMMITTED_TRIANGLE_HIT;
}

// Match the LLF consumer's attenuation before spending a visibility ray.
// Legacy gamma (1.6) can only decrease the normalized [0,1] window;
// using the unconverted value conservatively covers both lighting modes.
static const float kConsumerAttenuationCutoff = 1e-5f;
static const float kSurfaceShadowContributionCutoff = 1e-6f;
float NativeSurfaceAttenuationUpper(float distance, float distanceSquared, float radius, float4 metadata, float cone)
{
	const uint flags = asuint(metadata.z);
	if ((flags & POINT_LIGHT_FLAG_DISABLED) != 0u)
		return 0.0f;
	if ((flags & POINT_LIGHT_FLAG_LIGHTNING) != 0u)
		return 3.14159265f * metadata.y / max(distanceSquared + metadata.y, 1e-6f) * cone;
	const float normalized = saturate(distance / max(radius, 1e-6f));
	const float window = 1.0f - normalized * normalized;
	if ((flags & POINT_LIGHT_FLAG_PARTICLE) != 0u) {
		const float squared = window * window;
		return squared * squared * cone;
	}
	if ((flags & POINT_LIGHT_FLAG_INVERSE_SQUARE) != 0u) {
		const float t = saturate((radius - distance) * metadata.x);
		const float fade = t * t * (3.0f - 2.0f * t);
		// LLF uses 0.8 * 70^2 game-unit scale.
		return (0.8f * 70.0f * 70.0f) / (distanceSquared + metadata.y) * fade * cone;
	}
	return window * cone;
}

bool NativeSurfaceRayRelevant(float attenuation, float shadowStrength, float peakEmission)
{
	if (!isfinite(attenuation) || !isfinite(peakEmission))
		return true; // Invalid estimates never silently reject otherwise eligible rays.
	if (attenuation < kConsumerAttenuationCutoff || shadowStrength <= 0.0f)
		return false;
	// Keep at least unit emission in the estimate, so dim authored colors
	// cannot aggressively discard shadows later amplified by color settings.
	return max(1.0f, peakEmission) * attenuation * shadowStrength >= kSurfaceShadowContributionCutoff;
}

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
	const uint2 packed = id.xy;
	uint2 p;
	float3 world;
	float receiverDistance;
	const bool valid = ReadReceiver(packed, p, world, receiverDistance);
	if (any(packed >= PhysicalSize))
		return;
	if (!valid) {
		RawMask[packed] = float2(1, 0);
		return;
	}
	uint cluster;
	if (!NativeClusterWorldIndex(ClusterWords, world, cluster)) {
		RawMask[packed] = float2(1, receiverDistance);
		return;
	}
	const uint offset = NativeClusterOffset(cluster);
	const uint count = min(ClusterWords.Load(int3(NativeClusterTexel(offset), 0)), LightCount);
	float total = 0, visible = 0;
	[loop] for (uint ordinal = 0; ordinal < count; ++ordinal)
	{
		const uint lightIndex = NativeClusterLightIndex(ClusterWords, cluster, ordinal);
		if (lightIndex >= LightCount)
			continue;
		float4 light = Lights[lightIndex * LightStride];  // xyz vanilla position + vanilla radius
		float3 delta = light.xyz - world;
		float d2 = dot(delta, delta);
		if (d2 <= kNativeRayMinDistance * kNativeRayMinDistance || !isfinite(d2))
			continue;
		// Native reach is shadow-only; multiplier 1.0 preserves the light's vanilla radius.
		const float radius = max(light.w * GetReach(), kNativeRayMinDistance);
		if (d2 > radius * radius)
			continue;
		float d = sqrt(d2);
		if (d >= radius)
			continue;
		const float4 emission = Lights[lightIndex * LightStride + 1u];
		const float fraction = FadeRange;
		float fade = fraction <= 0.0f ? 1.0f :
		                                saturate((radius - d) / max(radius * fraction, 1e-4f));
		// Preserve offloading smoothstep; native surface shadows use a linear (1.0) curve.
		if (QualityMode == kShadowQualityOffloading)
			fade = fade * fade * (3.0f - 2.0f * fade);
		const float gradualFalloff = fade;
		float weight = emission.x * gradualFalloff / max(d2 + emission.y, 1.0f);
		const float cone = NativeConeFalloff(Lights[lightIndex * LightStride + 2u], delta);
		weight *= cone;
		if (weight <= 0 || !isfinite(weight))
			continue;

		const float4 surface = Lights[lightIndex * LightStride + 4u];
		const float attenuation = NativeSurfaceAttenuationUpper(d, d2, light.w, surface, cone);
		if (!NativeSurfaceRayRelevant(attenuation, gradualFalloff, surface.w)) {
			// A skipped shadow contributes neutral visibility to the combined mask.
			total += weight;
			visible += weight;
			continue;
		}

		const float exclusionRadius = NativeOverdrive != 0u ?
		                                  NearExclusionRadius * max(1.0f, Lights[lightIndex * LightStride + 3u].x) :
		                                  NearExclusionRadius;
		const bool hit = NativeSurfaceEmitterOccluded(world, delta / d, d, exclusionRadius);
		const float visibility = hit ? 1.0f - gradualFalloff : 1.0f;
#ifdef NATIVE_LIGHT_SLICES
		if (lightIndex < LightSlotCount && visibility < 1.0f)
			InterlockedOr(LightMask[uint3(packed, lightIndex / 32u)], 1u << (lightIndex & 31u));
#endif
		total += weight;
		visible += weight * visibility;
	}
	RawMask[packed] = float2(total > 1e-8f ? saturate(visible / total) : 1.0f, receiverDistance);
}
