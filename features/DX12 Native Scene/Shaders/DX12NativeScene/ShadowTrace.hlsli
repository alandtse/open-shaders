#include "Common/NativeRayVisibility.hlsli"
#include "Common/NativeClusterLayout.hlsli"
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
static const uint LightStride = 4u;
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
		weight *= NativeConeFalloff(Lights[lightIndex * LightStride + 2u], delta);
		if (weight <= 0 || !isfinite(weight))
			continue;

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
