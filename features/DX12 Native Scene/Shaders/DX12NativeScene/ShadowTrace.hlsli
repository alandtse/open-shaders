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
	uint FramePhase;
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
#ifndef NATIVE_FUSED_MODE
#define NATIVE_FUSED_MODE 0
#endif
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
#if NATIVE_FUSED_MODE == 0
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

#else
// The full-resolution output tile owns every pixel. A halo of current-frame
// samples is traced redundantly by adjacent groups; no cross-group dependency.
#if NATIVE_FUSED_MODE == 1
#define HALO 1
#elif NATIVE_FUSED_MODE == 2
#define HALO 2
#else
#define HALO 3
#endif
#define TILE_EXTENT (8 + 2 * HALO)
#define TILE_SAMPLES (TILE_EXTENT * TILE_EXTENT)
groupshared uint4 SampleHit[TILE_SAMPLES];
groupshared float3 SampleWorld[TILE_SAMPLES];
groupshared uint SampleCluster[TILE_SAMPLES];
groupshared uint SampleBits[TILE_SAMPLES];

bool IsSample(uint2 p)
{
#if NATIVE_FUSED_MODE == 1
	return ((p.x + p.y) & 1u) == FramePhase % 2u;
#elif NATIVE_FUSED_MODE == 2
	return ((p.x & 1u) | ((p.y & 1u) << 1u)) == FramePhase % 4u;
#else
	// One of six pixels in a 3x2 pattern, rotated in X over three frames.
	return (p.y & 1u) == ((p.x / 3u) & 1u) && p.x % 3u == (FramePhase % 3u + p.y / 2u) % 3u;
#endif
}
uint LocalIndex(int2 p) { return uint(p.y * TILE_EXTENT + p.x); }
int2 LocalPoint(uint index) { return int2(index % TILE_EXTENT, index / TILE_EXTENT); }

uint ReceiverCluster(float3 world)
{
	uint cluster;
	if (UseWorldClusters != 0u && NativeClusterWorldIndex(WorldClusterWords, world, cluster))
		return cluster;
	return 0xffffffffu;
}

#if NATIVE_FUSED_MODE == 1
uint HashSample(uint x)
{
	x ^= x >> 16u;
	x *= 0x7feb352du;
	x ^= x >> 15u;
	x *= 0x846ca68bu;
	return x ^ (x >> 16u);
}
float RandomSigned(uint x) { return float(HashSample(x) & 0x00ffffffu) * (2.0f / 16777215.0f) - 1.0f; }
#endif

uint TraceWord(float3 world, uint cluster, uint2 pixel, uint word)
{
	uint bits = 0u;
	uint cachedWord = 0xffffffffu, cachedBits = 0u;
	[loop] for (uint lightIndex = word * 32u; lightIndex < min(LightCount, (word + 1u) * 32u); ++lightIndex) {
		if (cluster != 0xffffffffu) {
			const uint source = asuint(Lights[lightIndex * LightStride + 3u].w);
			const uint sourceWord = source >> 5u;
			if (sourceWord != cachedWord) {
				cachedWord = sourceWord;
				cachedBits = WorldClusterWords.Load(int3(NativeClusterTexel(NativeClusterOffset(cluster) + 1u + 2u * sourceWord), 0));
			}
			if ((cachedBits & (1u << (source & 31u))) == 0u)
				continue;
		}
		const float4 light = Lights[lightIndex * LightStride];
		const float4 emission = Lights[lightIndex * LightStride + 1u];
		float3 delta = light.xyz - world;
		const float d2 = dot(delta, delta);
		const float radius = max(light.w * GetReach(), kNativeRayMinDistance);
		if (!isfinite(d2) || d2 <= kNativeRayMinDistance * kNativeRayMinDistance || d2 >= radius * radius)
			continue;
		const float fade = saturate((radius - sqrt(d2)) / max(radius * FadeRange, 1e-4f));
		const float weight = emission.x * fade * NativeConeFalloff(Lights[lightIndex * LightStride + 2u], delta) / max(d2 + emission.y, 1.0f);
		if (!(weight > 0.0f) || !isfinite(weight))
			continue;
#if NATIVE_FUSED_MODE == 1
		const uint seed = HashSample(pixel.x ^ HashSample(pixel.y) ^ HashSample(lightIndex) ^ HashSample(FramePhase));
		const float3 offset = float3(RandomSigned(seed), RandomSigned(seed + 1u), RandomSigned(seed + 2u));
		// Only Quality jitters the target: 1% of the authored emitter radius.
		delta += offset * (0.01f * emission.z / max(1.0f, length(offset)));
#endif
		const float distance = length(delta);
		if (!(distance > kNativeRayMinDistance) || !isfinite(distance))
			continue;
		const float exclusionRadius = NearExclusionRadius * max(1.0f, Lights[lightIndex * LightStride + 3u].x);
		if (NativeEmitterOccluded(Scene, CharacterScene, CharacterCastersEnabled != 0u, world, delta / distance, distance, exclusionRadius))
			bits |= 1u << (lightIndex & 31u);
	}
	return bits;
}

// Three nearby samples must belong to exactly the same hit triangle and
// enclose the receiver. Otherwise perform an exact current-frame query.
bool FindPlane(int2 local, out uint3 taps, out float3 weights, out float depth)
{
	taps = 0u; weights = 0.0f; depth = 0.0f;
	uint3 best = 0xffffffffu;
	uint3 metric = 0xffffffffu;
	[unroll] for (int y = -HALO; y <= HALO; ++y) {
		[unroll] for (int x = -HALO; x <= HALO; ++x) {
			const uint i = LocalIndex(local + int2(x, y));
			if (SampleHit[i].x == 0u)
				continue;
			const uint dist = uint(x*x + y*y);
			if (dist < metric.x) { metric = uint3(dist, metric.xy); best = uint3(i, best.xy); }
			else if (dist < metric.y) { metric = uint3(metric.x, dist, metric.y); best = uint3(best.x, i, best.y); }
			else if (dist < metric.z) { metric.z = dist; best.z = i; }
		}
	}
	if (best.z == 0xffffffffu)
		return false;
	const uint4 a = SampleHit[best.x], b = SampleHit[best.y], c = SampleHit[best.z];
	if (any(a.yzw != b.yzw) || any(a.yzw != c.yzw))
		return false;
	const float2 origin = float2(LocalPoint(best.x));
	const float2 u = float2(LocalPoint(best.y)) - origin, v = float2(LocalPoint(best.z)) - origin;
	const float2 q = float2(local) - origin;
	const float det = u.x*v.y - u.y*v.x;
	if (abs(det) < 0.5f)
		return false;
	const float s = (q.x*v.y - q.y*v.x) / det;
	const float t = (u.x*q.y - u.y*q.x) / det;
	weights = float3(1.0f-s-t, s, t);
	if (any(weights < -0.001f) || any(weights > 1.001f))
		return false;
	taps = best;
	depth = dot(weights, float3(asfloat(a.x), asfloat(b.x), asfloat(c.x)));
	return true;
}

[numthreads(8, 8, 1)]
void main(uint3 group : SV_GroupID, uint3 thread : SV_GroupThreadID, uint lane : SV_GroupIndex)
{
	const int2 origin = int2(group.xy * 8u) - HALO;
	[loop] for (uint i = lane; i < TILE_SAMPLES; i += 64u) {
		const int2 p = origin + LocalPoint(i);
		uint4 hit = 0u;
		float3 world = 0.0f;
		uint cluster = 0xffffffffu;
		if (all(p >= 0) && all(p < int2(Size)) && IsSample(uint2(p))) {
			uint2 exactPixel; float z; uint3 identity;
			if (TraceReceiver(uint2(p), exactPixel, world, z, identity)) {
				hit = uint4(asuint(z), identity);
				cluster = ReceiverCluster(world);
			}
		}
		SampleHit[i] = hit;
		SampleWorld[i] = world;
		SampleCluster[i] = cluster;
	}
	GroupMemoryBarrierWithGroupSync();
	const uint2 pixel = group.xy * 8u + thread.xy;
	const bool inside = all(pixel < Size);
	const int2 local = int2(thread.xy) + HALO;
	const uint center = LocalIndex(local);
	uint3 taps = 0u;
	float3 weights = 0.0f;
	float z = 0.0f;
	float3 world = 0.0f;
	bool valid = false, reconstructed = false;
	const bool sampled = inside && IsSample(pixel);
	if (sampled) {
		z = asfloat(SampleHit[center].x);
		valid = SampleHit[center].x != 0u;
		world = SampleWorld[center];
	} else if (inside) {
		reconstructed = FindPlane(local, taps, weights, z) && ReconstructPrimaryWorld(pixel, z, world);
		valid = reconstructed;
		if (!valid) {
			uint2 exactPixel; uint3 identity;
			valid = TraceReceiver(pixel, exactPixel, world, z, identity);
		}
	}
	const uint cluster = valid && !sampled && !reconstructed ? ReceiverCluster(world) : 0xffffffffu;
	if (inside)
		ReceiverDepth[pixel] = valid ? z : 0.0f;
	const uint words = (LightSlotCount + 31u) / 32u;
	// Batch by packed word: bounded LDS regardless of total light inventory.
	[loop] for (uint word = 0u; word < words; ++word) {
		[loop] for (uint i = lane; i < TILE_SAMPLES; i += 64u)
			SampleBits[i] = SampleHit[i].x != 0u ? TraceWord(SampleWorld[i], SampleCluster[i], uint2(origin + LocalPoint(i)), word) : 0u;
		GroupMemoryBarrierWithGroupSync();
		if (inside && valid) {
			uint bits;
			if (sampled)
				bits = SampleBits[center];
			else if (reconstructed) {
				// Preserve the FXC ABI: weighted majority per light, not blended darkness.
				const uint a = SampleBits[taps.x], b = SampleBits[taps.y], c = SampleBits[taps.z];
				bits = weights.x > 0.5f ? a : (weights.y > 0.5f ? b : (weights.z > 0.5f ? c : ((a & b) | (a & c) | (b & c))));
			} else
				bits = TraceWord(world, cluster, pixel, word);
			LightMask[uint3(pixel, word)] = bits;
		}
		GroupMemoryBarrierWithGroupSync();
	}
}
#endif
