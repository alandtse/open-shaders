RaytracingAccelerationStructure Scene : register(t0);
Texture2D<float> RasterDepth : register(t1);
StructuredBuffer<float4> Lights : register(t2);
RaytracingAccelerationStructure CharacterScene : register(t3);
RWTexture2D<float2> RawMask : register(u0);
#ifdef NATIVE_LIGHT_SLICES
// Same packed checkerboard coordinates as RawMask. Receiver distance in RawMask
// distinguishes invalid samples; do not invent visibility for the unsampled partner.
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
	uint CharacterCastersEnabled;
	float EmitterRadiusMultiplier;
};
static const float MinDistance = 0.5f;
static const float MaxDistance = 60000.0f;
static const uint LightStride = 4u;
#include "Common/NativeShadowRT.hlsli"
#include "Common/NativeLightCone.hlsli"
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

bool ReadReceiver(uint2 packed, out uint2 p, out float3 world, out float receiverDistance)
{
	p = 0;
	world = 0;
	receiverDistance = 0;
	if (any(packed >= PhysicalSize))
		return false;
	const uint2 logical = uint2(QualityMode != kShadowQualityQuality ? packed.x :
																		  ShadowLogicalX(packed.x, packed.y, FrameIndex & 1u),
		packed.y);
	const uint2 logicalSize = uint2(ShadowLogicalExtent(Size.x, QualityMode), ShadowLogicalExtent(Size.y, QualityMode));
	if (any(logical >= logicalSize))
		return false;
	p = uint2(ShadowRenderCoordinate(logical.x, Size.x, QualityMode),
		ShadowRenderCoordinate(logical.y, Size.y, QualityMode));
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

uint EmitterHash(uint value)
{
	value ^= value >> 16u;
	value *= 0x7feb352du;
	value ^= value >> 15u;
	value *= 0x846ca68bu;
	return value ^ (value >> 16u);
}

float EmitterRandom(uint seed, uint salt)
{
	return (float(EmitterHash(seed ^ salt) >> 9u) + 0.5f) / 8388608.0f;
}

float3 SampleEmitterOffset(float3 direction, float radius, uint2 pixel, uint lightID)
{
	const uint seed = EmitterHash(pixel.x * 0x9e3779b9u ^ pixel.y * 0x85ebca6bu ^
								  FrameIndex * 0xc2b2ae35u ^ lightID * 0x27d4eb2fu);
	const float radial = radius * sqrt(EmitterRandom(seed, 0x68bc21ebu));
	const float angle = EmitterRandom(seed, 0x02e5be93u) * 6.28318530718f;
	const float3 tangent = normalize(cross(abs(direction.z) < 0.9f ? float3(0, 0, 1) : float3(0, 1, 0), direction));
	const float3 bitangent = cross(direction, tangent);
	float sine, cosine;
	sincos(angle, sine, cosine);
	return radial * (cosine * tangent + sine * bitangent);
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
			const float radius = max(light.w * GetReach(), MinDistance) * 1.00001f;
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
	float receiverDistance;
	const bool valid = ReadReceiver(packed, p, world, receiverDistance);
	// All lanes participate before rejecting invalid receivers; large inventories
	// fall back to the complete ordered light loop rather than dropping lights.
	const bool tiled = LightCount >= kTileCullThreshold && LightCount <= kTileLightWordCount * 32u;
	if (tiled)
		BuildTileLightMask(lane, valid, world);
	if (any(packed >= PhysicalSize))
		return;
	if (!valid) {
		RawMask[packed] = float2(1, 0);
		return;
	}
	// Valid receiver with no applicable light: neutral, not an unsampled pixel.
	float total = 0, visible = 0;
	[loop] for (uint i = 0; i < LightCount;)
	{
		if (tiled) {
			const uint word = i / 32u;
			const uint remaining = TileLightMask[word] & (0xffffffffu << (i & 31u));
			if (remaining == 0u) {
				i = (word + 1u) * 32u;
				continue;
			}
			i = word * 32u + uint(firstbitlow(remaining));
		}
		const uint lightIndex = i++;
		float4 light = Lights[lightIndex * LightStride];  // xyz vanilla position + vanilla radius
		float3 delta = light.xyz - world;
		float d2 = dot(delta, delta);
		if (d2 <= MinDistance * MinDistance || !isfinite(d2))
			continue;
		// Native reach is shadow-only; multiplier 1.0 preserves the light's vanilla radius.
		const float radius = max(light.w * GetReach(), MinDistance);
		if (d2 > radius * radius)
			continue;
		float d = sqrt(d2);
		if (d >= radius)
			continue;
		const float4 emission = Lights[lightIndex * LightStride + 1u];
		const float fraction = FadeRange;
		float fade = fraction <= 0.0f ? 1.0f :
		                                saturate((radius - d) / max(radius * fraction, 1e-4f));
		fade = fade * fade * (3.0f - 2.0f * fade);
		const float gradualFalloff = fade;
		float weight = emission.x * gradualFalloff / max(d2 + emission.y, 1.0f);
		weight *= NativeConeFalloff(Lights[lightIndex * LightStride + 2u], delta);
		if (weight <= 0 || !isfinite(weight))
			continue;

		// One visibility ray per contributing light; only its endpoint changes.
		const float3 centerDirection = delta / d;
		const float sourceRadius = max(emission.z > 0.0f ? emission.z : light.w * 0.025f, 0.5f);
		const float multiplier = EmitterRadiusMultiplier >= 0.0f ? EmitterRadiusMultiplier : ShadowEmitterMultiplier(QualityMode);
		const float emitterRadius = min(sourceRadius * multiplier, d * 0.5f);
		const uint lightID = asuint(emission.w) != 0u ? asuint(emission.w) : lightIndex;
		float3 sampledDelta = delta;
		[branch] if (emitterRadius > 0.0f)
			sampledDelta += SampleEmitterOffset(centerDirection, emitterRadius, p, lightID);
		const float rayDistance = length(sampledDelta);
		const float3 rayDirection = sampledDelta / rayDistance;
		float tMax = min(rayDistance - MinDistance, MaxDistance);
		// In Overdrive, a consolidated emitter represents all absorbed lights.
		// Scale the actual exclusion sphere radius linearly with that count.
		const float exclusionRadius = NativeOverdrive != 0u ?
			NearExclusionRadius * max(1.0f, Lights[lightIndex * LightStride + 3u].x) : NearExclusionRadius;
		const float3 perpendicular = cross(delta, rayDirection);
		const float discriminant = exclusionRadius * exclusionRadius - dot(perpendicular, perpendicular);
		if (exclusionRadius > 0.0f && discriminant >= 0.0f)
			tMax = min(tMax, dot(delta, rayDirection) - sqrt(discriminant) - MinDistance);
		float visibility = 1.0f;
		if (tMax > MinDistance) {
			RayDesc ray;
			ray.Origin = world + rayDirection * MinDistance;
			ray.Direction = rayDirection;
			ray.TMin = MinDistance;
			ray.TMax = tMax;
			RayQuery<RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH> query;
			query.TraceRayInline(Scene, RAY_FLAG_NONE, 0xFF, ray);
			while (query.Proceed()) {}
			// Fade the occlusion itself, not just its light weight.
			bool hit = query.CommittedStatus() == COMMITTED_TRIANGLE_HIT;
			if (!hit && CharacterCastersEnabled != 0u) {
				RayQuery<RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH> characterQuery;
				characterQuery.TraceRayInline(CharacterScene, RAY_FLAG_NONE, 0xFF, ray);
				while (characterQuery.Proceed()) {}
				hit = characterQuery.CommittedStatus() == COMMITTED_TRIANGLE_HIT;
			}
			if (hit)
				visibility = 1.0f - gradualFalloff;
		}
#ifdef NATIVE_LIGHT_SLICES
		if (lightIndex < LightSlotCount && visibility < 1.0f)
			InterlockedOr(LightMask[uint3(packed, lightIndex / 32u)], 1u << (lightIndex & 31u));
#endif
		total += weight;
		visible += weight * visibility;
	}
	RawMask[packed] = float2(total > 1e-8f ? saturate(visible / total) : 1.0f, receiverDistance);
}
