#include "Common/Math.hlsli"
#include "ScreenSpacePhysicalParticles/Core/WaterRipples.hlsli"

Texture2D<float2> PreviousDensity : register(t0);
Texture2D<float> RippleWaterHeight : register(t7);
Texture2D<float4> Flowmap : register(t1);
Texture2D<uint> MixedSources : register(t2);
Texture2D<uint> CoherentSources : register(t3);
Texture2D<uint> PreviousTiles : register(t4);
#ifdef PLAN_WATER
RWStructuredBuffer<uint2> PlannedTiles : register(u0);
RWByteAddressBuffer PlannedArgs : register(u1);
#else
StructuredBuffer<uint2> ActiveTiles : register(t5);
RWTexture2D<float2> OutputDensity : register(u0);
RWTexture1D<uint> OutputActivity : register(u1);
RWTexture2D<uint> OutputTiles : register(u2);
#endif
SamplerState LinearClampSampler : register(s0);

cbuffer WaterField : register(b0)
{
	float2 Center;
	float2 PreviousCenter;
	float Extent;
	float FlowStep;
	float DiffusionBlend;
	float DecayMultiplier;
	float CoreReleaseFraction;
	float FlowOffsetX;
	float FlowOffsetY;
	float FlowWidth;
	float FlowHeight;
	uint DensityActive;
	float2 InverseDimensions;
	float WaterOpacity;
	float WaterReserved;
	float FlowDisplacementBound;
	float RippleDelta;
	float4 RippleMapping;
	float4 RippleWaterMapping;
};

groupshared uint GroupDensityActive;
groupshared uint2 GroupFlowDimensions;
static const float MIN_ACTIVE_DENSITY = 1.0f / 65536.0f;

float2 LoadPrevious(float2 uv)
{
	if (any(uv < 0.0f) || any(uv >= 1.0f))
		return 0.0f;
	return PreviousDensity.SampleLevel(LinearClampSampler, uv, 0);
}

#ifdef PLAN_WATER
uint PreviousFootprint(uint2 group, out int2 lower, out uint width)
{
	lower = 0;
	width = 1;
	if (FlowDisplacementBound < 0.0f)
		return 65;
	float2 texelWorld = Extent * InverseDimensions;
	float2 shift = (Center - PreviousCenter) / texelWorld;
	float2 radius = ceil(FlowDisplacementBound / texelWorld) + 3.0f;
	int2 dimensions = int2(round(rcp(InverseDimensions)));
	lower = int2(floor(float2(group * 8) + shift - radius));
	int2 upper = int2(ceil(float2(group * 8 + 7) + shift + radius));
	if (any(upper < 0) || any(lower >= dimensions))
		return 0;
	lower = clamp(lower, 0, dimensions - 1) >> 3;
	upper = clamp(upper, 0, dimensions - 1) >> 3;
	if (any(upper - lower > 7))
		return 65;
	width = upper.x - lower.x + 1;
	return width * (upper.y - lower.y + 1);
}

groupshared uint PlannedCount;
groupshared uint PlannedOffset;

[numthreads(8, 8, 1)] void PlanMain(uint3 id : SV_DispatchThreadID, uint lane : SV_GroupIndex) {
	if (lane == 0)
		PlannedCount = 0;
	if (all(id.xy == 0))
		PlannedArgs.Store2(4, uint2(1, 1));
	GroupMemoryBarrierWithGroupSync();
	bool active = false;
	uint2 dimensions = uint2(round(rcp(InverseDimensions))) / 8;
	if (all(id.xy < dimensions)) {
		int2 lower;
		uint width;
		uint count = PreviousFootprint(id.xy, lower, width);
		active = count > 64;
		[loop] for (uint i = 0; i < count && !active; ++i)
			active = PreviousTiles.Load(int3(lower + int2(i % width, i / width), 0)) != 0;
	}
	uint slot = 0;
	if (active)
		InterlockedAdd(PlannedCount, 1, slot);
	GroupMemoryBarrierWithGroupSync();
	if (lane == 0 && PlannedCount != 0)
		PlannedArgs.InterlockedAdd(0, PlannedCount, PlannedOffset);
	GroupMemoryBarrierWithGroupSync();
	if (active)
		PlannedTiles[PlannedOffset + slot] = id.xy;
}
#else

float2 GetFlowVelocity(float2 worldPosition, uint2 flowDimensions)
{
	if (FlowStep <= 0.0f || FlowWidth <= 0.0f || FlowHeight <= 0.0f ||
		flowDimensions.x == 0u || flowDimensions.y == 0u)
		return 0.0f;

	float2 flowUV = float2(
		(worldPosition.x / 4096.0f + FlowOffsetX) / FlowWidth,
		1.0f - (worldPosition.y / 4096.0f + FlowOffsetY) / FlowHeight);
	if (any(flowUV < 0.0f) || any(flowUV >= 1.0f))
		return 0.0f;

	float4 flow = Flowmap.SampleLevel(
		LinearClampSampler,
		flowUV,
		0);
	float2 direction = flow.xy * 2.0f - 1.0f;
	float directionLength = length(direction);
	if (directionLength <= 0.05f)
		return 0.0f;
	// The Y-flipped address mapping places RG in the density field's XY basis.
	return direction / directionLength * FlowStep * flow.w;
}

float2 GetRippleDisplacement(float2 worldPosition)
{
	if (RippleDelta <= 0 || RippleMapping.z <= 0 || RippleWaterMapping.z <= 0)
		return 0;
	float2 rippleUV = (worldPosition - RippleMapping.xy) * RippleMapping.z + 0.5f;
	if (any(rippleUV <= 0) || any(rippleUV >= 1))
		return 0;
	float2 waterUV = (worldPosition - RippleWaterMapping.xy) * float2(1, -1) * RippleWaterMapping.z + 0.5f;
	if (any(waterUV < 0) || any(waterUV >= 1))
		return 0;
	float height = RippleWaterHeight.Load(int3(uint2(waterUV * RippleWaterMapping.w), 0));
	if (!isfinite(height) || height <= -90000.0f)
		return 0;
	return SSPPWaterRippleVelocity(float3(worldPosition, height), RippleMapping) * RippleDelta;
}

float2 GetRippleTransfer(float2 worldPosition, float texelWidth)
{
	float2 transfer = GetRippleDisplacement(worldPosition) / texelWidth;
	return transfer / max(1.0f, abs(transfer.x) + abs(transfer.y));
}

[numthreads(8, 8, 1)] void AdvectMain(uint3 dispatchID : SV_DispatchThreadID, uint groupIndex : SV_GroupIndex, uint3 groupID : SV_GroupID) {
#	ifdef COMPACT_WATER
	groupID.xy = ActiveTiles[groupID.x];
	dispatchID.xy = groupID.xy * 8 + uint2(groupIndex % 8, groupIndex / 8);
#	endif
	if (groupIndex == 0u) {
		GroupDensityActive = 0u;
		GroupFlowDimensions = 0u;
		if (FlowWidth > 0.0f && FlowHeight > 0.0f) {
			uint flowWidth, flowHeight;
			Flowmap.GetDimensions(flowWidth, flowHeight);
			GroupFlowDimensions = uint2(flowWidth, flowHeight);
		}
	}
	GroupMemoryBarrierWithGroupSync();

	float2 texel = InverseDimensions;
	float2 uv = (float2(dispatchID.xy) + 0.5f) * texel;
	float2 worldPosition = Center + (uv - 0.5f) * Extent;

	float2 displacement = GetFlowVelocity(worldPosition, GroupFlowDimensions);
	float2 midpointDisplacement = displacement;
	[branch] if (any(displacement != 0.0f))
	{
		float2 midpointWorld = worldPosition - displacement * 0.5f;
		midpointDisplacement = GetFlowVelocity(midpointWorld, GroupFlowDimensions);
	}
	float2 previousWorld = worldPosition - midpointDisplacement;
	float2 previousUV = (previousWorld - PreviousCenter) / Extent + 0.5f;
	float2 density = LoadPrevious(previousUV);
	float texelWidth = Extent * texel.x;
	bool rippleActive = RippleDelta > 0 && RippleMapping.z > 0 &&
	                    all(abs(previousWorld - RippleMapping.xy) < 0.5f / max(RippleMapping.z, EPSILON_MAPPING_SCALE) + texelWidth);
	float2 left = 0, right = 0, bottom = 0, top = 0;
	if (DiffusionBlend > 0 || rippleActive) {
		left = LoadPrevious(previousUV - float2(texel.x, 0));
		right = LoadPrevious(previousUV + float2(texel.x, 0));
		bottom = LoadPrevious(previousUV - float2(0, texel.y));
		top = LoadPrevious(previousUV + float2(0, texel.y));
	}
	float2 transported = density;
	[branch] if (rippleActive && any(density + left + right + bottom + top > 0))
	{
		float2 transfer = GetRippleTransfer(previousWorld, texelWidth);
		transported = density * (1.0f - abs(transfer.x) - abs(transfer.y));
		transported += left * max(GetRippleTransfer(previousWorld - float2(texelWidth, 0), texelWidth).x, 0);
		transported += right * max(-GetRippleTransfer(previousWorld + float2(texelWidth, 0), texelWidth).x, 0);
		transported += bottom * max(GetRippleTransfer(previousWorld - float2(0, texelWidth), texelWidth).y, 0);
		transported += top * max(-GetRippleTransfer(previousWorld + float2(0, texelWidth), texelWidth).y, 0);
	}
	[branch] if (DiffusionBlend > 0.0f)
	{
		float2 cardinalNeighbors = right + left + top + bottom;
		float2 diagonalNeighbors = LoadPrevious(previousUV + texel) +
		                           LoadPrevious(previousUV - texel) +
		                           LoadPrevious(previousUV + float2(texel.x, -texel.y)) +
		                           LoadPrevious(previousUV + float2(-texel.x, texel.y));
		float2 isotropicNeighborhood = (cardinalNeighbors * 4.0f + diagonalNeighbors) / 20.0f;
		density.x = lerp(transported.x, isotropicNeighborhood.x, DiffusionBlend);
		density.y = lerp(transported.y, isotropicNeighborhood.y, DiffusionBlend * 0.03f);
	}
	else density = transported;
	float released = density.y * saturate(CoreReleaseFraction);
	density += float2(released, -released);
	// Impacts were deposited before recentering, in the previous field's mapping.
	int2 sourceOffset = int2(round((Center - PreviousCenter) / (Extent * texel)));
	int2 sourcePixel = int2(dispatchID.xy) + sourceOffset;
	int2 dimensions = int2(round(rcp(texel)));
	if (all(sourcePixel >= 0) && all(sourcePixel < dimensions)) {
		density += float2(
					   MixedSources.Load(int3(sourcePixel, 0)),
					   CoherentSources.Load(int3(sourcePixel, 0))) /
		           65536.0f;
	}
	density = clamp(density * DecayMultiplier, 0.0f, 16.0f);
	density.x = density.x >= MIN_ACTIVE_DENSITY ? density.x : 0.0f;
	density.y = density.y >= MIN_ACTIVE_DENSITY ? density.y : 0.0f;
	OutputDensity[dispatchID.xy] = density;
	if (density.x + density.y > 0.0f)
		InterlockedOr(GroupDensityActive, 1u);

	GroupMemoryBarrierWithGroupSync();
	if (groupIndex == 0u) {
		OutputTiles[groupID.xy] = GroupDensityActive;
		if (GroupDensityActive != 0u)
			InterlockedAdd(OutputActivity[0], 1u);
	}
}
#endif
