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
	uint Reserved;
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
static const float FadeRange = kRayTracedFade;
float GetReach() { return ShadowReach > 0.0f ? ShadowReach : kNativeSurfaceShadowReach; }
static const uint kTileThreads = 64u;
static const uint kTileLightWordCount = 128u;
static const uint kTileCullThreshold = 32u;
groupshared uint TileMinimumOrdered[3];
groupshared uint TileMaximumOrdered[3];
groupshared uint TileLightMask[kTileLightWordCount];

// The resident TLAS currently contains admitted opaque triangles. A closest
// hit (not an any-hit shadow query) supplies the primary receiver position.
// DX11 rejects the result if its actual raster receiver is not at this depth.
float ClosestReceiverDistance(RaytracingAccelerationStructure scene, RayDesc ray, out uint3 identity)
{
	identity = 0u;
	RayQuery<RAY_FLAG_FORCE_OPAQUE> query;
	query.TraceRayInline(scene, RAY_FLAG_NONE, 0xff, ray);
	while (query.Proceed()) {}
	if (query.CommittedStatus() != COMMITTED_TRIANGLE_HIT)
		return -1.0f;
	identity = uint3(query.CommittedInstanceIndex(), query.CommittedGeometryIndex(), query.CommittedPrimitiveIndex());
	return query.CommittedRayT();
}

bool TraceReceiver(uint2 packed, out uint2 p, out float3 world, out float depth, out uint3 identity)
{
	p = 0;
	world = 0;
	depth = 0.0f;
	identity = 0u;
	if (any(packed >= PhysicalSize))
		return false;
	p = packed;
	float2 clip = 2.0f * (float2(p) + 0.5f) / float2(Size) - 1.0f;
	clip.y = -clip.y;
	// Use the actual uploaded projection, not the Reverse Z feature setting.
	// Standard Z maps near/far to 0/1; reversed Z maps them to 1/0.
	const float4 endpoint0 = mul(InverseProjection, float4(clip, 0.0f, 1.0f));
	const float4 endpoint1 = mul(InverseProjection, float4(clip, 1.0f, 1.0f));
	if (!all(isfinite(endpoint0)) || !all(isfinite(endpoint1)))
		return false;
	// Compare absolute view-space axial depths without dividing by w.
	// This also orders a homogeneous far endpoint at infinity correctly.
	const bool reversed = abs(endpoint0.z) * abs(endpoint1.w) >
	                      abs(endpoint1.z) * abs(endpoint0.w);
	const float4 nearView = reversed ? endpoint1 : endpoint0;
	const float4 farView = reversed ? endpoint0 : endpoint1;
	if (abs(nearView.w) < 1e-8f)
		return false;
	const float4 nearWorld = mul(InverseView, float4(nearView.xyz / nearView.w, 1.0f));
	if (!all(isfinite(nearWorld)) || abs(nearWorld.w) < 1e-8f)
		return false;
	const float3 origin = nearWorld.xyz / nearWorld.w;
	// For an infinite far plane, use an interior point to establish the
	// outward direction and the largest finite DXR ray extent.
	const bool infiniteFar = farView.w == 0.0f;
	const float4 directionView = infiniteFar ?
		mul(InverseProjection, float4(clip, 0.5f, 1.0f)) : farView;
	if (!all(isfinite(directionView)) || directionView.w == 0.0f)
		return false;
	const float4 directionWorld = mul(InverseView, float4(directionView.xyz / directionView.w, 1.0f));
	if (!all(isfinite(directionWorld)) || abs(directionWorld.w) < 1e-8f)
		return false;
	const float3 segment = directionWorld.xyz / directionWorld.w - origin;
	const float lengthSquared = dot(segment, segment);
	if (!isfinite(lengthSquared) || lengthSquared <= 1e-8f)
		return false;
	RayDesc ray;
	ray.Origin = origin + PositionAdjust.xyz;
	ray.Direction = segment * rsqrt(lengthSquared);
	ray.TMin = 0.0f;
	ray.TMax = infiniteFar ? 3.402823466e+38f : sqrt(lengthSquared);
	if (!all(isfinite(ray.Origin)))
		return false;
	float hit = ClosestReceiverDistance(Scene, ray, identity);
	if (CharacterCastersEnabled != 0u) {
		if (hit >= 0.0f)
			ray.TMax = min(ray.TMax, hit);
		uint3 movingIdentity;
		const float moving = ClosestReceiverDistance(CharacterScene, ray, movingIdentity);
		if (moving >= 0.0f && (hit < 0.0f || moving < hit)) {
			hit = moving;
			identity = movingIdentity;
			// Reserve the high bit to distinguish the two TLASes.
			identity.x |= 0x80000000u;
		}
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
	uint3 identity;
	const bool valid = TraceReceiver(packed, p, world, receiverDepth, identity);
	if (all(packed < PhysicalSize))
		ReceiverDepth[packed] = valid ? receiverDepth : 0.0f;
	// All lanes participate before rejecting invalid receivers; large inventories
	// fall back to the complete ordered light loop rather than dropping lights.
	const bool tiled = NativeOverdrive != 0u && UseWorldClusters == 0u && LightCount >= kTileCullThreshold && LightCount <= kTileLightWordCount * 32u;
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
	// The compact source mapping is monotonically ordered; reuse each fetched full
	// inventory membership word across the shadow emitters represented by it.
	uint cachedSourceWord = 0xffffffffu;
	uint cachedSourceBits = 0u;
	// Out-of-grid receivers deliberately retain the full candidate loop.
	// Exactly one invocation owns this pixel. Accumulate in inventory order;
	// the pre-dispatch clear supplies zero for untouched words and invalid pixels.
#ifdef NATIVE_LIGHT_SLICES
	uint outputWord = 0xffffffffu;
	uint occludedBits = 0u;
#endif
	[loop] for (uint i = 0; i < LightCount;)
	{
		if (tiled) {
			const uint word = i / 32u;
			const uint candidates = TileLightMask[word];
			const uint remaining = candidates & (0xffffffffu << (i & 31u));
			if (remaining == 0u) {
				i = (word + 1u) * 32u;
				continue;
			}
			i = word * 32u + uint(firstbitlow(remaining));
		}
		const uint lightIndex = i++;
		// Cluster membership is indexed by the full lighting inventory, not the compact shadow slot.
		[branch] if (clustered) {
			const uint sourceIndex = asuint(Lights[lightIndex * LightStride + 3u].w);
			const uint sourceWord = sourceIndex >> 5u;
			if (sourceWord != cachedSourceWord) {
				cachedSourceWord = sourceWord;
				cachedSourceBits = WorldClusterWords.Load(int3(NativeClusterTexel(NativeClusterOffset(cluster) + 1u + 2u * sourceWord), 0));
			}
			if ((cachedSourceBits & (1u << (sourceIndex & 31u))) == 0u)
				continue;
		}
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
