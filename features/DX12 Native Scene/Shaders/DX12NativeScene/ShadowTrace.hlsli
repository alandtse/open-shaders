#include "Common/NativeRayVisibility.hlsli"
#include "Common/NativeClusterLayout.hlsli"
#include "Common/PointLightFlags.hlsli"
#include "Common/NativeSurfaceVisibility.hlsli"
RaytracingAccelerationStructure Scene : register(t0);
Texture2D<float> RasterDepth : register(t1);
StructuredBuffer<float4> Lights : register(t2);
Texture2D<uint> ClusterWords : register(t3);
RWTexture2D<uint> SurfaceAtlas : register(u0);
cbuffer ShadowInputs : register(b0)
{
	row_major float4x4 InverseProjection;
	row_major float4x4 InverseView;
	row_major float4x4 ViewProjection;
	float4 PositionAdjust;
	uint2 Size;
	uint LightCount;
	uint AtlasWords;
	float ShadowReach;
	float NearExclusionRadius;
	uint NativeOverdrive;
	uint UnifiedSurface;
};
static const uint LightStride = 5u;
#include "Common/NativeLightCone.hlsli"
#include "Common/NativeShadowRT.hlsli"
float GetReach() { return ShadowReach > 0.0f ? ShadowReach : kNativeSurfaceShadowReach; }

bool ReadReceiver(uint2 pixel, out float3 world)
{
	world = 0.0f;
	const float z = RasterDepth.Load(int3(pixel, 0));
	if (!isfinite(z) || z <= 0.0f || z >= 1.0f)
		return false;
	const float2 clip = (float2(pixel) + 0.5f) / float2(Size) * float2(2.0f, -2.0f) + float2(-1.0f, 1.0f);
	const float4 v = mul(InverseProjection, float4(clip, z, 1.0f));
	if (!all(isfinite(v)) || abs(v.w) < 1e-8f)
		return false;
	const float4 w = mul(InverseView, float4(v.xyz / v.w, 1.0f));
	if (!all(isfinite(w)) || abs(w.w) < 1e-8f)
		return false;
	world = w.xyz / w.w + PositionAdjust.xyz;
	return all(isfinite(world));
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

bool TraceLocalLight(uint lightIndex, float3 world)
{
	const uint base = lightIndex * LightStride;
	const float4 light = Lights[base];
	const float3 delta = light.xyz - world;
	const float d2 = dot(delta, delta);
	const float radius = light.w * GetReach();
	if (!isfinite(d2) || d2 <= kNativeRayMinDistance * kNativeRayMinDistance || d2 >= radius * radius)
		return false;
	const float d = sqrt(d2);
	const float strength = saturate((radius - d) / max(radius * kRayTracedFade, 1e-4f));
	const float4 emission = Lights[base + 1u];
	const float cone = NativeConeFalloff(Lights[base + 2u], delta);
	if (emission.x <= 0.0f || !isfinite(emission.x) || cone <= 0.0f || strength <= 0.0f)
		return false;
	const float4 surface = Lights[base + 4u];
	const float attenuation = NativeSurfaceAttenuationUpper(d, d2, light.w, surface, cone);
	if (!NativeSurfaceRayRelevant(attenuation, strength, surface.w))
		return false;
	const float exclusionRadius = NativeOverdrive != 0u ?
		NearExclusionRadius * max(1.0f, Lights[base + 3u].x) : NearExclusionRadius;
	return NativeSurfaceEmitterOccluded(world, delta / d, d, exclusionRadius);
}

void StoreCameraHeader()
{
	SurfaceAtlas[NativeSurfaceTexel(1u)] = Size.x;
	SurfaceAtlas[NativeSurfaceTexel(2u)] = Size.y;
	SurfaceAtlas[NativeSurfaceTexel(3u)] = LightCount;
	[unroll] for (uint row = 0; row < 4u; ++row) {
		[unroll] for (uint col = 0; col < 4u; ++col) {
			const uint index = row * 4u + col;
			SurfaceAtlas[NativeSurfaceTexel(4u + index)] = asuint(ViewProjection[row][col]);
			SurfaceAtlas[NativeSurfaceTexel(20u + index)] = asuint(InverseProjection[row][col]);
			SurfaceAtlas[NativeSurfaceTexel(36u + index)] = asuint(InverseView[row][col]);
		}
	}
	[unroll] for (uint axis = 0; axis < 3u; ++axis)
		SurfaceAtlas[NativeSurfaceTexel(52u + axis)] = asuint(PositionAdjust[axis]);
}

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID)
{
	if (any(id.xy >= Size))
		return;
	const uint pixels = Size.x * Size.y;
	const uint pixel = id.y * Size.x + id.x;
	if (pixel == 0u)
		StoreCameraHeader();
	for (uint light = pixel; light < LightCount; light += pixels) {
		const uint2 token = asuint(Lights[light * LightStride + 3u].yz);
		SurfaceAtlas[NativeSurfaceTexel(kSurfaceTokenStart + 2u * light)] = token.x;
		SurfaceAtlas[NativeSurfaceTexel(kSurfaceTokenStart + 2u * light + 1u)] = token.y;
	}
	const uint pointer = kSurfaceHeaderWords + pixel;
	float3 world;
	uint cluster = 0u;
	uint count = 0u;
	if (ReadReceiver(id.xy, world) && NativeClusterWorldIndex(ClusterWords, world, cluster))
		count = min(ClusterWords.Load(int3(NativeClusterTexel(NativeClusterOffset(cluster)), 0)), LightCount);
	const uint words = (count + 31u) / 32u;
	if (words == 0u) {
		SurfaceAtlas[NativeSurfaceTexel(pointer)] = 0u;
		return;
	}

	// One reservation per active wave, not one atomic per light or receiver.
	const uint waveWords = WaveActiveSum(words);
	const uint prefix = WavePrefixSum(words);
	uint base = 0u;
	if (WaveIsFirstLane())
		InterlockedAdd(SurfaceAtlas[uint2(0, 0)], waveWords, base);
	base = WaveReadLaneFirst(base);
	const uint begin = kSurfaceHeaderWords + pixels + base + prefix;
	if (begin >= AtlasWords || words > AtlasWords - begin) {
		// Record the full demand in the counter; next completed readback
		// grows the pool. Never expose a partial or out-of-bounds bitset.
		SurfaceAtlas[NativeSurfaceTexel(pointer)] = 0u;
		return;
	}
	SurfaceAtlas[NativeSurfaceTexel(pointer)] = begin;
	for (uint word = 0u; word < words; ++word) {
		uint occluded = 0u;
		const uint first = word * 32u;
		for (uint ordinal = first; ordinal < min(first + 32u, count); ++ordinal) {
			const uint lightIndex = NativeClusterLightIndex(ClusterWords, cluster, ordinal);
			if (lightIndex < LightCount && TraceLocalLight(lightIndex, world))
				occluded |= 1u << (ordinal - first);
		}
		SurfaceAtlas[NativeSurfaceTexel(begin + word)] = occluded;
	}
}
