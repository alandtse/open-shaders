#include "Common/NativeRayVisibility.hlsli"
#include "Common/NativeClusterLayout.hlsli"
RaytracingAccelerationStructure Scene : register(t0);
// Receiver depth is an OUTPUT used only to validate the DX11 consumer.
RWTexture2D<float> ReceiverDepth : register(u1);
// Per-chunk center sample: projected depth, instance/scene, geometry, primitive.
// This private GPU buffer never changes the DX11 visibility ABI.
RWStructuredBuffer<uint4> PrimaryGrid : register(u2);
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
	uint PrimaryDivisor;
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
	const uint2 logicalSize = uint2(ShadowLogicalExtent(Size.x, QualityMode), ShadowLogicalExtent(Size.y, QualityMode));
	if (any(packed >= logicalSize))
		return false;
	p = uint2(ShadowRenderCoordinate(packed.x, Size.x, QualityMode),
		ShadowRenderCoordinate(packed.y, Size.y, QualityMode));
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


uint2 PrimaryGridExtent()
{
	return uint2(PrimaryReceiverExtent(Size.x, PrimaryDivisor), PrimaryReceiverExtent(Size.y, PrimaryDivisor));
}

uint2 ChunkCenter(uint2 chunk)
{
	return uint2(PrimaryReceiverCenter(chunk.x, Size.x, PrimaryDivisor),
		PrimaryReceiverCenter(chunk.y, Size.y, PrimaryDivisor));
}

uint4 LoadPrimary(uint2 chunk, uint2 extent)
{
	return PrimaryGrid[chunk.y * extent.x + chunk.x];
}

[numthreads(8, 8, 1)]
void PrimaryMain(uint3 id : SV_DispatchThreadID)
{
	const uint2 extent = PrimaryGridExtent();
	if (any(id.xy >= extent))
		return;
	const uint2 center = ChunkCenter(id.xy);
	uint2 pixel;
	float3 world;
	float depth;
	uint3 identity;
	const bool valid = TraceReceiver(center, pixel, world, depth, identity);
	PrimaryGrid[id.y * extent.x + id.x] = valid ? uint4(asuint(depth), identity) : uint4(0u, 0u, 0u, 0u);
}

bool SamePrimaryTriangle(uint4 a, uint4 b)
{
	const float depth = asfloat(b.x);
	return isfinite(depth) && depth > 0.0f && depth < 1.0f && all(a.yzw == b.yzw);
}

// NDC depth is affine across a projected planar triangle. Require the
// available axial neighbors to identify that very triangle, not merely a
// similar depth. Near silhouettes, fine geometry and discontinuities, refine
// using the full-resolution closest-hit path instead of sharing a center hit.
bool PrimarySlope(uint2 chunk, uint2 extent, uint4 center, uint axis, out float slope)
{
	slope = 0.0f;
	const uint coordinate = chunk[axis];
	const uint limit = extent[axis];
	if (limit < 2u)
		return false;
	const uint2 step = axis == 0u ? uint2(1u, 0u) : uint2(0u, 1u);
	const float centerDepth = asfloat(center.x);
	const uint2 centerPixel = ChunkCenter(chunk);
	if (coordinate > 0u) {
		const uint2 previous = chunk - step;
		const uint4 sampleValue = LoadPrimary(previous, extent);
		if (!SamePrimaryTriangle(center, sampleValue))
			return false;
		const uint2 previousPixel = ChunkCenter(previous);
		slope = (centerDepth - asfloat(sampleValue.x)) / float(centerPixel[axis] - previousPixel[axis]);
	}
	if (coordinate + 1u < limit) {
		const uint2 next = chunk + step;
		const uint4 sampleValue = LoadPrimary(next, extent);
		if (!SamePrimaryTriangle(center, sampleValue))
			return false;
		const uint2 nextPixel = ChunkCenter(next);
		const float span = float(nextPixel[axis] - centerPixel[axis]);
		const float nextSlope = (asfloat(sampleValue.x) - centerDepth) / span;
		if (coordinate > 0u && abs(slope - nextSlope) * span > 2e-6f)
			return false;
		slope = coordinate > 0u ? 0.5f * (slope + nextSlope) : nextSlope;
	}
	return isfinite(slope);
}

bool ReconstructPrimaryWorld(uint2 pixel, float depth, out float3 world)
{
	world = 0.0f;
	if (!isfinite(depth) || depth <= 0.0f || depth >= 1.0f)
		return false;
	float2 clip = 2.0f * (float2(pixel) + 0.5f) / float2(Size) - 1.0f;
	clip.y = -clip.y;
	const float4 view = mul(InverseProjection, float4(clip, depth, 1.0f));
	if (!all(isfinite(view)) || abs(view.w) < 1e-8f)
		return false;
	const float4 position = mul(InverseView, float4(view.xyz / view.w, 1.0f));
	if (!all(isfinite(position)) || abs(position.w) < 1e-8f)
		return false;
	world = position.xyz / position.w + PositionAdjust.xyz;
	return all(isfinite(world));
}

bool ResolveReceiver(uint2 packed, out uint2 pixel, out float3 world, out float depth)
{
	pixel = packed;
	world = 0.0f;
	depth = 0.0f;
	if (any(packed >= PhysicalSize) || any(packed >= Size))
		return false;
	uint3 identity;
	[branch] if (PrimaryDivisor == 1u)
		return TraceReceiver(packed, pixel, world, depth, identity);
	const uint2 extent = PrimaryGridExtent();
	const uint2 chunk = packed / PrimaryDivisor;
	const uint2 centerPixel = ChunkCenter(chunk);
	const uint4 center = LoadPrimary(chunk, extent);
	const float centerDepth = asfloat(center.x);
	// The center is already an exact primary query, including misses.
	if (all(packed == centerPixel)) {
		depth = centerDepth;
		return ReconstructPrimaryWorld(pixel, depth, world);
	}
	float slopeX = 0.0f, slopeY = 0.0f;
	[branch] if (centerDepth > 0.0f && centerDepth < 1.0f &&
		PrimarySlope(chunk, extent, center, 0u, slopeX) &&
		PrimarySlope(chunk, extent, center, 1u, slopeY)) {
		depth = centerDepth + dot(float2(slopeX, slopeY), float2(packed) - float2(centerPixel));
		if (ReconstructPrimaryWorld(pixel, depth, world))
			return true;
	}
	// A center miss or different primitive is not evidence that the whole
	// chunk is empty. Preserve full-density visibility by tracing this pixel.
	return TraceReceiver(packed, pixel, world, depth, identity);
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
	const bool valid = ResolveReceiver(packed, p, world, receiverDepth);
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
