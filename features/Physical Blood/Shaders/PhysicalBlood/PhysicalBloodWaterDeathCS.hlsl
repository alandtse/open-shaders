#include "Common/FloatBits.hlsli"
#include "ScreenSpacePhysicalParticles/Core/ParticleCommon.hlsli"

RWTexture2D<uint> MixedWaterSources : register(u0);
RWTexture1D<uint> WaterActivity : register(u1);
RWTexture2D<uint> CoherentWaterSources : register(u4);
RWTexture2D<uint> WaterTiles : register(u5);

cbuffer PhysicalBloodWaterDeath : register(b7)
{
	float2 WaterFieldCenter;
	float WaterFieldExtent;
	float WaterImpactSizeMultiplier;

	float WaterImpactStrength;
	uint PaintCount;
	float2 WaterDeathPadding;

	// XY is absolute position, Z is stain radius, W is integrated pigment mass.
	float4 Paints[32];
};

#include "PhysicalBlood/PhysicalBloodWaterDeposit.hlsli"

[numthreads(32, 1, 1)] void PaintWaterDeathsMain(uint3 dispatchID : SV_DispatchThreadID) {
	uint index = dispatchID.x;
	if (index >= min(PaintCount, 32u))
		return;
	float4 paint = Paints[index];
	if (!all(FloatBits::IsFinite(paint)) || paint.z < 0.0f || paint.w <= 0.0f ||
		!all(FloatBits::IsFinite(WaterFieldCenter)) ||
		!FloatBits::IsFinite(WaterFieldExtent) || WaterFieldExtent <= 0.0f ||
		!FloatBits::IsFinite(WaterImpactSizeMultiplier) || WaterImpactSizeMultiplier < 0.0f ||
		!FloatBits::IsFinite(WaterImpactStrength) || WaterImpactStrength <= 0.0f)
		return;
	// Clamping to 100 matches the CPU backlog bound so 32 overlapping paints cannot overflow uint fixed-point.
	float amount = min(paint.w, 100.0f);
	if (DepositWaterSource(paint.xy, paint.z, min(amount, 1.0f),
			float3(0.0f, 0.0f, 0.0f), float3(0.0f, 0.0f, 1.0f), max(amount, 1.0f))) {
		uint ignored;
		InterlockedOr(WaterActivity[0], 1u, ignored);
	}
}
