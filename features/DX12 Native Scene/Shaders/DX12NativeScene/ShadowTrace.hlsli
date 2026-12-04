#include "Common/NativeRayVisibility.hlsli"
#include "Common/NativeClusterLayout.hlsli"
RaytracingAccelerationStructure Scene : register(t0);
// Receiver depth is an OUTPUT used only to validate the DX11 consumer.
RWTexture2D<float> ReceiverDepth : register(u1);
StructuredBuffer<float4> Lights : register(t2);
RaytracingAccelerationStructure CharacterScene : register(t3);
Texture2D<uint> WorldClusterWords : register(t4);
#ifdef NATIVE_LIGHT_SLICES
RWTexture2DArray<uint> LightMask : register(u0);
#endif
cbuffer ShadowInputs : register(b0)
{
	row_major float4x4 InverseProjection;
	row_major float4x4 InverseView;
	row_major float4x4 ViewProjection;
	float4 PositionAdjust;
	uint2 Size;
	uint LightCount;
	uint FrameIndex;
	uint2 PhysicalSize;
	uint LightSlotCount;
	float ShadowReach;
	float NearExclusionRadius;
	uint NativeOverdrive;
	uint CharacterCastersEnabled;
	uint UseWorldClusters;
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
static const uint kTileThreads = 64u;
static const uint kTileLightWordCount = 128u;
static const uint kTileCullThreshold = 32u;
groupshared uint TileMinimumOrdered[3];
groupshared uint TileMaximumOrdered[3];
groupshared uint TileLightMask[kTileLightWordCount];

// The resident TLAS currently contains admitted opaque triangles. A closest
// hit (not an any-hit shadow query) supplies the primary receiver position.
// DX11 rejects the result if its actual raster receiver is not at this depth.
float ClosestReceiverDistance(RaytracingAccelerationStructure scene, RayDesc ray)
{
	RayQuery<RAY_FLAG_FORCE_OPAQUE> query;
	query.TraceRayInline(scene, RAY_FLAG_NONE, 0xff, ray);
	while (query.Proceed()) {}
	return query.CommittedStatus() == COMMITTED_TRIANGLE_HIT ? query.CommittedRayT() : -1.0f;
}

bool TraceReceiver(uint2 packed, out uint2 p, out float3 world, out float depth)
{
	p = 0;
	world = 0;
	depth = 0.0f;
	if (any(packed >= PhysicalSize))
		return false;
	const uint2 logicalSize = uint2(ShadowLogicalExtent(Size.x, QualityMode), ShadowLogicalExtent(Size.y, QualityMode));
	if (any(packed >= logicalSize))
		return false;
	p = uint2(ShadowRenderCoordinate(packed.x, Size.x, QualityMode),
		ShadowRenderCoordinate(packed.y, Size.y, QualityMode));
	float2 clip = 2.0f * (float2(p) + 0.5f) / float2(Size) - 1.0f;
	clip.y = -clip.y;
	const float4 nearView = mul(InverseProjection, float4(clip, 0.0f, 1.0f));
	const float4 farView = mul(InverseProjection, float4(clip, 1.0f, 1.0f));
	if (!all(isfinite(nearView)) || !all(isfinite(farView)) || abs(nearView.w) < 1e-8f || abs(farView.w) < 1e-8f)
		return false;
	const float4 nearWorld = mul(InverseView, float4(nearView.xyz / nearView.w, 1.0f));
	const float4 farWorld = mul(InverseView, float4(farView.xyz / farView.w, 1.0f));
	if (!all(isfinite(nearWorld)) || !all(isfinite(farWorld)) || abs(nearWorld.w) < 1e-8f || abs(farWorld.w) < 1e-8f)
		return false;
	const float3 origin = nearWorld.xyz / nearWorld.w;
	const float3 segment = farWorld.xyz / farWorld.w - origin;
	const float lengthSquared = dot(segment, segment);
	if (!isfinite(lengthSquared) || lengthSquared <= 1e-8f)
		return false;
	RayDesc ray;
	ray.Origin = origin + PositionAdjust.xyz;
	ray.Direction = segment * rsqrt(lengthSquared);
	ray.TMin = 0.0f;
	ray.TMax = sqrt(lengthSquared);
	if (!all(isfinite(ray.Origin)))
		return false;
	float hit = ClosestReceiverDistance(Scene, ray);
	if (CharacterCastersEnabled != 0u) {
		if (hit >= 0.0f)
			ray.TMax = min(ray.TMax, hit);
		const float moving = ClosestReceiverDistance(CharacterScene, ray);
		if (moving >= 0.0f && (hit < 0.0f || moving < hit))
			hit = moving;
	}
	if (!isfinite(hit) || hit < 0.0f)
		return false;
	const float3 relative = origin + ray.Direction * hit;
	const float4 projected = mul(ViewProjection, float4(relative, 1.0f));
	if (!all(isfinite(projected)) || abs(projected.w) < 1e-8f)
		return false;
	const float z = projected.z / projected.w;
	world = relative + PositionAdjust.xyz;
	if (!all(isfinite(world)) || !isfinite(z) || z <= 0.0f || z >= 1.0f)
		return false;
	depth = z;
	return true;
}

uint OrderedFloat(float value)
{
	const uint bits = asuint(value);
	return bits ^ ((bits & 0x80000000u) != 0u ? 0xffffffffu : 0x80000000u);
}

float DecodeOrderedFloat(uint value)
{
	return asfloat(value ^ ((value & 0x80000000u) != 0u ? 0x80000000u : 0xffffffffu));
}

void BuildTileLightMask(uint lane, bool valid, float3 world)
{
	const float extreme = 3.402823466e+38f;
	const bool finiteReceiver = valid && all(isfinite(world));
	const uint wordCount = (LightCount + 31u) / 32u;
	if (lane < 3u) {
		TileMinimumOrdered[lane] = OrderedFloat(extreme);
		TileMaximumOrdered[lane] = OrderedFloat(-extreme);
	}
	for (uint word = lane; word < wordCount; word += kTileThreads)
		TileLightMask[word] = 0u;
	GroupMemoryBarrierWithGroupSync();

	const float3 waveLower = WaveActiveMin(finiteReceiver ? world : float3(extreme, extreme, extreme));
	const float3 waveUpper = WaveActiveMax(finiteReceiver ? world : float3(-extreme, -extreme, -extreme));
	if (WaveIsFirstLane()) {
		[unroll] for (uint axis = 0u; axis < 3u; ++axis)
		{
			InterlockedMin(TileMinimumOrdered[axis], OrderedFloat(waveLower[axis]));
			InterlockedMax(TileMaximumOrdered[axis], OrderedFloat(waveUpper[axis]));
		}
	}
	GroupMemoryBarrierWithGroupSync();

	const float3 lower = float3(DecodeOrderedFloat(TileMinimumOrdered[0]), DecodeOrderedFloat(TileMinimumOrdered[1]), DecodeOrderedFloat(TileMinimumOrdered[2]));
	const float3 upper = float3(DecodeOrderedFloat(TileMaximumOrdered[0]), DecodeOrderedFloat(TileMaximumOrdered[1]), DecodeOrderedFloat(TileMaximumOrdered[2]));
	if (all(lower <= upper)) {
		[loop] for (uint lightIndex = lane; lightIndex < LightCount; lightIndex += kTileThreads)
		{
			const float4 light = Lights[lightIndex * LightStride];
			const float radius = max(light.w * GetReach(), kNativeRayMinDistance) * 1.00001f;
			const float3 delta = max(max(lower - light.xyz, light.xyz - upper), 0.0f);
			const float distanceSquared = dot(delta, delta);
			if (!isfinite(distanceSquared) || !isfinite(radius) || distanceSquared <= radius * radius)
				InterlockedOr(TileLightMask[lightIndex / 32u], 1u << (lightIndex & 31u));
		}
	}
	GroupMemoryBarrierWithGroupSync();
}
[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID, uint lane : SV_GroupIndex) {
	const uint2 packed = id.xy;
	uint2 p;
	float3 world;
	float receiverDepth;
	const bool valid = TraceReceiver(packed, p, world, receiverDepth);
	if (all(packed < PhysicalSize))
		ReceiverDepth[packed] = valid ? receiverDepth : 0.0f;
	// All lanes participate before rejecting invalid receivers; large inventories
	// fall back to the complete ordered light loop rather than dropping lights.
	const bool tiled = UseWorldClusters == 0u && LightCount >= kTileCullThreshold && LightCount <= kTileLightWordCount * 32u;
	if (tiled)
		BuildTileLightMask(lane, valid, world);
	if (any(packed >= PhysicalSize))
		return;
	if (!valid)
		return;
	uint cluster = 0u;
	bool clustered = false;
	[branch] if (UseWorldClusters != 0u)
		clustered = NativeClusterWorldIndex(WorldClusterWords, world, cluster);
	// Out-of-grid receivers deliberately retain the full candidate loop.
	// Exactly one invocation owns this pixel. Accumulate in inventory order;
	// the pre-dispatch clear supplies zero for untouched words and invalid pixels.
#ifdef NATIVE_LIGHT_SLICES
	uint outputWord = 0xffffffffu;
	uint occludedBits = 0u;
#endif
	[loop] for (uint i = 0; i < LightCount;)
	{
		if (tiled || clustered) {
			const uint word = i / 32u;
			uint candidates;
			[branch] if (clustered)
				candidates = WorldClusterWords.Load(int3(NativeClusterTexel(NativeClusterOffset(cluster) + 1u + 2u * word), 0));
			else
				candidates = TileLightMask[word];
			const uint remaining = candidates & (0xffffffffu << (i & 31u));
			if (remaining == 0u) {
				i = (word + 1u) * 32u;
				continue;
			}
			i = word * 32u + uint(firstbitlow(remaining));
		}
		const uint lightIndex = i++;
#ifdef NATIVE_LIGHT_SLICES
		const uint wordIndex = lightIndex >> 5u;
		if (wordIndex != outputWord) {
			if (occludedBits != 0u)
				LightMask[uint3(packed, outputWord)] = occludedBits;
			outputWord = wordIndex;
			occludedBits = 0u;
		}
#endif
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
		const bool hit = NativeEmitterOccluded(Scene, CharacterScene, CharacterCastersEnabled != 0u,
			world, delta / d, d, exclusionRadius);
		const float visibility = hit ? 1.0f - gradualFalloff : 1.0f;
#ifdef NATIVE_LIGHT_SLICES
		if (lightIndex < LightSlotCount && visibility < 1.0f)
			occludedBits |= 1u << (lightIndex & 31u);
#endif
	}
#ifdef NATIVE_LIGHT_SLICES
	if (occludedBits != 0u)
		LightMask[uint3(packed, outputWord)] = occludedBits;
#endif
}
