#include "SnowDeformation/Coverage.hlsli"
#include "SnowDeformation/UpdateParams.hlsli"

#include "SnowDeformation/TransportState.hlsli"
StructuredBuffer<SnowNode> Redistribution : register(t3);
Texture2D<float4> LandGrid : register(t4);
RWTexture2D<float4> Blanket : register(u0);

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
	clearance = (uint)land.w & 0x1efu;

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

// Each 8x8 group covers four original land cells per axis. Stage a three-node
// halo of transported relief only. Material caps, coverage, footprints and
// underlying slopes never enter the subdivision filter.
groupshared float4 Base[25];
groupshared uint capClear[25];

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
	return (capClear[i] & (1u << ((d.y + 1) * 3 + d.x + 1))) != 0;
}
float capLift(int i, int2 d)
{
	if (!clearCorner(i, d) || !clearCorner(i + 1, d - int2(2, 0)) ||
		!clearCorner(i + 5, d - int2(0, 2)) || !clearCorner(i + 6, d - 2))
		return 0;
	float2 t = float2(d) * .5;
	float2 base = lerp(lerp(Base[i].xy, Base[i + 1].xy, t.x),
		lerp(Base[i + 5].xy, Base[i + 6].xy, t.x), t.y);
	return max(0, base.x - base.y);
}
#include "SnowDeformation/BankSmoothing.hlsli"

[numthreads(8, 8, 1)] void main(uint3 tid : SV_DispatchThreadID, uint3 local : SV_GroupThreadID, uint lane : SV_GroupIndex) {
	int2 start = int2(tid.xy) - int2(local.xy);
	if (lane < 25)
		Base[lane] = CoarseSample(((start >> 1) + int2(lane % 5, lane / 5)) & 127, capClear[lane]);
	int2 windowMin = 2 * BlanketCell.xy;

	float amount = saturate(asfloat(BlanketCell.z)) * saturate(BlanketShape.w);
	bool soften = amount > 0 && BlanketShape.z > 0;
	uint count = soften ? 196 : 100;
	[loop] for (uint k = lane; k < count; k += 64)
	{
		int2 offset = soften ? int2(k % 14, k / 14) - 3 : int2(k % 10, k / 10) - 1;
		int2 cell = windowMin + ((start + offset - windowMin) & 255);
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
		[loop] for (uint t = lane; t < 144; t += 64)
		{
			int k = (t / 12 + 1) * 14 + t % 12 + 1;
			float shape = saturate(asfloat(BlanketCell.w));
			float sum = shoulderPair(k, 1, 1, 2, shape) + shoulderPair(k, -1, 2, 1, shape) + shoulderPair(k, 14, 4, 8, shape) + shoulderPair(k, -14, 8, 4, shape);
			shoulders[t] = rawSnow[k].x + amount * sum;
		}
		GroupMemoryBarrierWithGroupSync();
		// BlanketShape.z is zero when inactive and 1 + rounding otherwise.
		float finish = saturate(BlanketShape.z - 1) * amount * saturate(asfloat(BlanketCell.w));
		[loop] for (uint i = lane; i < 100; i += 64)
		{
			int k = (i / 10 + 2) * 14 + i % 10 + 2;
			int t = (i / 10 + 1) * 12 + i % 10 + 1;
			float value = shoulders[t];
			[branch] if (finish > 0 && (rawMask[k] & 15u))
			{
				float sum = roundPair(k, t, 1, 1, 1, 2, BlanketShape.z) + roundPair(k, t, -1, -1, 2, 1, BlanketShape.z) + roundPair(k, t, 14, 12, 4, 8, BlanketShape.z) + roundPair(k, t, -14, -12, 8, 4, BlanketShape.z);
				value += finish * sum;
			}
			relief[i] = value;
			mask[i] = rawMask[k];
		}
		GroupMemoryBarrierWithGroupSync();
	}
	int i = (local.y / 2) * 5 + local.x / 2;
	// Interpolate the correction across 16-unit render samples. With no
	// confirmations (or transport disabled), preserve the original blanket.
	float4 lift = 0;
	[branch] if (BlanketShape.z > 0 && (capClear[i] | capClear[i + 1] | capClear[i + 5] | capClear[i + 6]))
	{
		int2 d = int2(local.xy & 1);
		lift = float4(capLift(i, d), capLift(i, d + int2(1, 0)), capLift(i, d + int2(0, 1)), capLift(i, d + 1));
	}
	float4 offsets = subdivide((local.y + 1) * 10 + local.x + 1, saturate(BlanketShape.w));
	[unroll] for (int y = 0; y < 2; y++)
	{
		[unroll] for (int x = 0; x < 2; x++)
		{
			float2 t = (2 * (local.xy & 1) + uint2(x, y)) * .25;
			float4 base = lerp(lerp(Base[i], Base[i + 1], t.x), lerp(Base[i + 5], Base[i + 6], t.x), t.y);
			if (BlanketShape.z > 0 && base.w >= .999 && base.x > 0) {
				base.y += lerp(lerp(lift.x, lift.y, x * .5), lerp(lift.z, lift.w, x * .5), y * .5);
				float depth = clamp(base.x + offsets[2 * y + x], 0, 64);
				base.y = base.y >= base.x * .999 ? depth : min(base.y, depth);
				base.x = depth;
			}
			Blanket[tid.xy * 2 + uint2(x, y)] = base;
		}
	}
}
