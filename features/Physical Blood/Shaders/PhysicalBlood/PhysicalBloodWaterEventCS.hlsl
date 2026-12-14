#include "Common/Math.hlsli"
#include "PhysicalBlood/PhysicalBloodCommon.hlsli"
#include "ScreenSpacePhysicalParticles/Core/ParticleCommon.hlsli"

StructuredBuffer<SSPPParticleExitEvent> ExitEvents : register(t0);
Texture2D<float> RainOcclusionHeight : register(t1);
RWTexture2D<uint> MixedWaterSources : register(u0);
RWTexture1D<uint> WaterActivity : register(u1);
RWStructuredBuffer<PhysicalBloodOwnedSplat> OwnedSplats : register(u2);
RWStructuredBuffer<uint> SplatState : register(u3);
RWTexture2D<uint> CoherentWaterSources : register(u4);
RWTexture2D<uint> WaterTiles : register(u5);
RWStructuredBuffer<uint> Counters : register(u7);

cbuffer PhysicalBloodTerminalEvent : register(b7)
{
	float2 WaterFieldCenter;
	float WaterFieldExtent;
	float WaterImpactSizeMultiplier;

	float WaterImpactStrength;
	float CurrentTime;
	float RainAge;
	uint SplatCapacity;

	float4 RainCapture;
};

#include "PhysicalBlood/PhysicalBloodWaterDeposit.hlsli"

// position is the absolute impact point; RainCapture is XY center/half extent/texel size.
bool SplatExposedToRain(float3 position)
{
	if ((asuint(RainAge) & 0x80000000u) != 0u || RainCapture.z <= 0.0f)
		return false;
	float2 uv = (position.xy - RainCapture.xy) / (2.0f * RainCapture.z) * float2(1, -1) + 0.5f;
	if (any(uv < 0.0f) || any(uv >= 1.0f))
		return false;
	uint width, height;
	RainOcclusionHeight.GetDimensions(width, height);
	if (width == 0u || height == 0u)
		return false;
	float overhead = RainOcclusionHeight.Load(int3(uint2(uv * float2(width, height)), 0));
	return isfinite(overhead) && overhead > -90000.0f &&
	       overhead <= position.z + max(2.0f * RainCapture.w, 2.0f);
}

void StoreOwnedSplat(SSPPParticleExitEvent eventRecord)
{
	if (SplatCapacity == 0u)
		return;
	uint frameOrdinal;
	InterlockedAdd(SplatState[4], 1u, frameOrdinal);
	if (frameOrdinal >= SplatCapacity) {
		InterlockedAdd(SplatState[3], 1u);
		return;
	}
	uint serial;
	InterlockedAdd(SplatState[0], 1u, serial);
	uint slot = serial % SplatCapacity;
	float3 normal = SSPPSafeNormalize(
		eventRecord.SurfaceNormal, float3(0.0f, 0.0f, 1.0f));
	float variation = eventRecord.Variation;
	float speedSquared = dot(eventRecord.Velocity, eventRecord.Velocity);
	float inverseSpeed = speedSquared > EPSILON_DIVISION_COARSE ? rsqrt(speedSquared) : 0.0f;
	float3 impactDirection = inverseSpeed > 0.0f ?
	                             eventRecord.Velocity * inverseSpeed :
	                             float3(0.0f, 0.0f, -1.0f);
	float3 surfaceTravel = impactDirection - normal * dot(impactDirection, normal);
	float surfaceTravelSquared = dot(surfaceTravel, surfaceTravel);
	float3 tangent;
	float3 bitangent;
	if (surfaceTravelSquared > 0.0025f) {
		bitangent = -surfaceTravel * rsqrt(surfaceTravelSquared);
		tangent = SSPPSafeNormalize(
			cross(bitangent, normal), float3(1.0f, 0.0f, 0.0f));
	} else {
		float3 reference = abs(normal.z) < 0.95f ?
		                       float3(0.0f, 0.0f, 1.0f) :
		                       float3(0.0f, 1.0f, 0.0f);
		tangent = SSPPSafeNormalize(
			cross(reference, normal), float3(1.0f, 0.0f, 0.0f));
		bitangent = cross(normal, tangent);
		float sine;
		float cosine;
		sincos(variation * Math::TAU, sine, cosine);
		float3 rotatedTangent = tangent * cosine + bitangent * sine;
		bitangent = -tangent * sine + bitangent * cosine;
		tangent = rotatedTangent;
	}
	PhysicalBloodOwnedSplat splat = (PhysicalBloodOwnedSplat)0;
	splat.Position = eventRecord.Position;
	splat.SpawnTime = CurrentTime;
	splat.Tangent = tangent;
	splat.Radius = max(eventRecord.Radius, 0.0f);
	splat.Bitangent = bitangent;
	splat.LongitudinalExtent = 1.0f;
	splat.Opacity = saturate(eventRecord.Amount);
	splat.RainAgeAtSpawn = asfloat(asuint(abs(RainAge)) |
								   (SplatExposedToRain(eventRecord.Position) ? 0u : 0x80000000u));
	splat.Variation = (eventRecord.SurfacePad.x & SSPP_EXIT_RIBBON_POINT) != 0u ?
	                      (float(PhysicalBloodRoundAtlasIndex) + 0.5f) / 25.0f :
	                      variation;
	splat.Serial = serial + 1u;
	OwnedSplats[slot] = splat;
}

[numthreads(64, 1, 1)] void ConsumeTerminalEventsMain(uint3 dispatchID : SV_DispatchThreadID) {
	uint eventCount = min(Counters[SSPPEventCountCounter], SSPPEventCapacity);
	uint eventIndex = dispatchID.x;
	if (eventIndex >= eventCount || SSPPDispatchRoute >= SSPP_MAX_EVENT_ROUTES)
		return;
	SSPPParticleExitEvent eventRecord = ExitEvents[eventIndex];
	if (eventRecord.EventRoute != SSPPDispatchRoute)
		return;
	if (all(isfinite(eventRecord.Position)) && isfinite(eventRecord.Radius) &&
		all(isfinite(eventRecord.Velocity)) && isfinite(eventRecord.Amount) &&
		all(isfinite(eventRecord.SurfaceNormal)) &&
		isfinite(eventRecord.FeatureScalar)) {
		if (eventRecord.CollisionChannel == SSPP_COLLISION_WORLD_SOLID) {
			StoreOwnedSplat(eventRecord);
		} else if (eventRecord.CollisionChannel == SSPP_COLLISION_WATER &&
				   DepositWaterSource(
					   eventRecord.Position.xy,
					   max(eventRecord.Radius, 0.0f),
					   max(eventRecord.Amount, 0.0f),
					   eventRecord.Velocity,
					   eventRecord.SurfaceNormal)) {
			uint ignored;
			InterlockedOr(WaterActivity[0], 1u, ignored);
		}
	}
	InterlockedAdd(
		Counters[SSPPEventsConsumedCounterBase + SSPPDispatchRoute], 1u);
}
