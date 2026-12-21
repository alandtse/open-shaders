#include "SnowDeformation/Coverage.hlsli"
#include "SnowDeformation/UpdateParams.hlsli"

#include "SnowDeformation/TransportState.hlsli"
StructuredBuffer<SnowNode> Redistribution : register(t3);
Texture2D<float4> LandGrid : register(t4);
RWTexture2D<float4> Blanket : register(u0);
static const int coarseWidth = 5;
static const uint coarseNodeCount = coarseWidth * coarseWidth;

float4 LandAt(int2 world)
{
	return LandGrid.Load(int3(world & (BLANKET_TEXELS - 1), 0));
}

float NeighbourHeight(int2 world, float fallback)
{
	float4 land = LandAt(world);
	return land.y < 0.0 ? fallback : land.x;
}

float4 CoarseSample(int2 slot, out uint clearance)
{
	const int2 world = BlanketCell.xy + ((slot - BlanketCell.xy) & (BLANKET_TEXELS - 1));
	const float4 land = LandAt(world);
	clearance = (uint)land.w & STLandClearanceMask;

	float4 raise = 0.0;
	[branch] if (land.y >= 0.0)
	{
		const float slopeX = (NeighbourHeight(world + int2(1, 0), land.x) - NeighbourHeight(world - int2(1, 0), land.x)) / (2.0 * BLANKET_CELL);
		const float slopeY = (NeighbourHeight(world + int2(0, 1), land.x) - NeighbourHeight(world - int2(0, 1), land.x)) / (2.0 * BLANKET_CELL);
		const float normalZ = rsqrt(1.0 + slopeX * slopeX + slopeY * slopeY);

		const float2 windowPosition = float2(world * BLANKET_CELL) - float2(OriginCell.xy) * Control.z;
		const float2 worldPosition = float2(world) * BLANKET_CELL;
		const float snow = SnowCoverAt(worldPosition, windowPosition, land.x, normalZ);

		raise = float4(BlanketShape.x, BlanketShape.x * saturate(land.z), snow, 1);
	}
	return raise;
}

groupshared float4 Base[coarseNodeCount];
groupshared uint capClear[coarseNodeCount];

// Ignore zero-weight corners. Every contributing cap must have a direct
// clearance result at this 32-unit node. Never lift an original cap centre.
bool clearCorner(int i, int2 d)
{
	if (any(abs(d) == 2))
		return true;
	if (Base[i].w == 0)
		return false;
	if (Base[i].y >= Base[i].x)
		return true;
	return (capClear[i] & (1u << ((d.y + 1) * STLandClearanceRowStride + d.x + 1))) != 0;
}
float capLift(int i, int2 d)
{
	if (!clearCorner(i, d) || !clearCorner(i + 1, d - int2(2, 0)) ||
		!clearCorner(i + coarseWidth, d - int2(0, 2)) || !clearCorner(i + coarseWidth + 1, d - 2))
		return 0;
	float2 t = float2(d) * .5;
	float2 base = lerp(lerp(Base[i].xy, Base[i + 1].xy, t.x),
		lerp(Base[i + coarseWidth].xy, Base[i + coarseWidth + 1].xy, t.x), t.y);
	return max(0, base.x - base.y);
}
#include "SnowDeformation/BankSmoothing.hlsli"

[numthreads(8, 8, 1)] void main(uint3 tid : SV_DispatchThreadID, uint3 local : SV_GroupThreadID, uint lane : SV_GroupIndex) {
	int2 start = int2(tid.xy) - int2(local.xy);
	if (lane < coarseNodeCount)
		Base[lane] = CoarseSample(((start >> 1) + int2(lane % coarseWidth, lane / coarseWidth)) & (BLANKET_TEXELS - 1), capClear[lane]);
	int2 windowMin = 2 * BlanketCell.xy;

	float amount = saturate(asfloat(BlanketCell.z)) * saturate(BlanketShape.w);
	bool soften = amount > 0 && BlanketShape.z > 0;
	uint count = soften ? rawCount : reliefCount;
	[loop] for (uint k = lane; k < count; k += 64)
	{
		int2 offset = soften ? int2(k % rawWidth, k / rawWidth) - rawGridOffset : int2(k % reliefWidth, k / reliefWidth) - reliefGridOffset;
		int2 cell = windowMin + ((start + offset - windowMin) & (STGridWidth - 1));
		float2 sampleData = 0;
		uint bits = 0;
		[branch] if (BlanketShape.z > 0)
		{
			SnowNode n = Redistribution[SnowSlot(cell)];
			if (all(n.cell == cell) && isfinite(n.delta)) {
				sampleData = float2(n.delta, n.edge);
				bits = n.reason == 0 ? n.links : 0;
			}
		}
		if (soften) {
			rawSnow[k] = sampleData;
			rawMask[k] = bits;
		} else {
			relief[k] = sampleData.x;
			mask[k] = bits;
		}
	}
	GroupMemoryBarrierWithGroupSync();
	[branch] if (soften)
	{
		[loop] for (uint t = lane; t < shoulderCount; t += 64)
		{
			int k = (t / shoulderWidth + shoulderRawInset) * rawWidth + t % shoulderWidth + shoulderRawInset;
			float shape = saturate(asfloat(BlanketCell.w));
			float sum = shoulderPair(k, 1, eastLink, westLink, shape) + shoulderPair(k, -1, westLink, eastLink, shape) + shoulderPair(k, rawWidth, northLink, southLink, shape) + shoulderPair(k, -rawWidth, southLink, northLink, shape);
			shoulders[t] = rawSnow[k].x + amount * sum;
		}
		GroupMemoryBarrierWithGroupSync();
		// BlanketShape.z is zero when inactive and 1 + rounding otherwise.
		float finish = saturate(BlanketShape.z - 1) * amount * saturate(asfloat(BlanketCell.w));
		[loop] for (uint i = lane; i < reliefCount; i += 64)
		{
			int k = (i / reliefWidth + reliefRawInset) * rawWidth + i % reliefWidth + reliefRawInset;
			int t = (i / reliefWidth + shoulderRawInset) * shoulderWidth + i % reliefWidth + shoulderRawInset;
			float value = shoulders[t];
			[branch] if (finish > 0 && (rawMask[k] & STCardinalLinkMask))
			{
				float sum = roundPair(k, t, 1, 1, eastLink, westLink, BlanketShape.z) + roundPair(k, t, -1, -1, westLink, eastLink, BlanketShape.z) + roundPair(k, t, rawWidth, shoulderWidth, northLink, southLink, BlanketShape.z) + roundPair(k, t, -rawWidth, -shoulderWidth, southLink, northLink, BlanketShape.z);
				value += finish * sum;
			}
			relief[i] = value;
			mask[i] = rawMask[k];
		}
		GroupMemoryBarrierWithGroupSync();
	}
	int i = (local.y / 2) * coarseWidth + local.x / 2;
	// Interpolate the correction across 16-unit render samples. With no
	// confirmations (or transport disabled), preserve the original blanket.
	float4 lift = 0;
	[branch] if (BlanketShape.z > 0 && (capClear[i] | capClear[i + 1] | capClear[i + coarseWidth] | capClear[i + coarseWidth + 1]))
	{
		int2 d = int2(local.xy & 1);
		lift = float4(capLift(i, d), capLift(i, d + int2(1, 0)), capLift(i, d + int2(0, 1)), capLift(i, d + 1));
	}
	float4 offsets = subdivide((local.y + 1) * reliefWidth + local.x + 1, saturate(BlanketShape.w));
	[unroll] for (int y = 0; y < 2; y++)
	{
		[unroll] for (int x = 0; x < 2; x++)
		{
			float2 t = (2 * (local.xy & 1) + uint2(x, y)) * .25;
			float4 base = lerp(lerp(Base[i], Base[i + 1], t.x), lerp(Base[i + coarseWidth], Base[i + coarseWidth + 1], t.x), t.y);
			if (BlanketShape.z > 0 && base.w >= STFullCoverage && base.x > 0) {
				base.y += lerp(lerp(lift.x, lift.y, x * .5), lerp(lift.z, lift.w, x * .5), y * .5);
				float depth = clamp(base.x + offsets[2 * y + x], 0, STMaxDepth);
				base.y = base.y >= base.x * STFullCoverage ? depth : min(base.y, depth);
				base.x = depth;
			}
			Blanket[tid.xy * 2 + uint2(x, y)] = base;
		}
	}
}
