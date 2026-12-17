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
// Each workgroup stages 14x14 raw nodes, 12x12 ST22 shoulders and
// 10x10 rounded values for subdivision. Halos match across group seams.
groupshared float2 rawSnow[196];  // delta, signed obstacle exposure
groupshared uint rawMask[196];
groupshared float shoulders[144];
float shoulderPair(int k, int offset, uint bit, uint reverseBit)
{
	int l = k + offset;
	if (!(rawMask[k] & bit) || !(rawMask[l] & reverseBit))
		return 0;
	float2 a = rawSnow[k], b = rawSnow[l];
	float low = min(a.y, b.y), high = max(a.y, b.y);
	// The strongest blending occurs where sheltered snow meets open
	// ground. Fade inside banks and toward the windward face.
	// Reprofile steep internal drops without shaving supported, gently
	// sloping crests. Symmetric pair weights keep the sum unchanged.
	float crest = smoothstep(6, 10, max(a.x, b.x));
	float inside = lerp(.13, .11 * smoothstep(7, 10, abs(a.x - b.x)), crest);
	float lee = smoothstep(.05, .15, -high);
	float shape = saturate(asfloat(BlanketCell.w));
	float weight = smoothstep(.05, .14, -low) * lerp(.22 - .16 * lee, lerp(.24, inside, lee), shape) * (1 - smoothstep(.05, .15, high));
	float d = b.x - a.x;
	return weight * smoothstep(1, 5, abs(d)) * d;
}
// Round linked slopes using the same pair correction from either end.
// Narrow crests give up less.
float roundPair(int k, int t, int rawOffset, int offset, uint bit, uint reverseBit)
{
	int l = k + rawOffset;
	if (!(rawMask[k] & bit) || !(rawMask[l] & reverseBit))
		return 0;
	float a = shoulders[t], b = shoulders[t + offset];
	float low = min(rawSnow[k].y, rawSnow[l].y), high = max(rawSnow[k].y, rawSnow[l].y);
	float shelter = smoothstep(.05, .20, -low) * (1 - smoothstep(.05, .20, high));
	uint routes = countbits(rawMask[b > a ? l : k] & 15u);
	float ridge = (routes == 1 ? .96 : routes == 2 ? .71 :
													 .24) *
	              smoothstep(0, 7, max(a, b));
	float weight = (.21 - .09 * smoothstep(.05, .23, -high)) * (1 - ridge * (.55 + .45 * smoothstep(.05, .20, -high)) * (1 - .76 * smoothstep(8, 13, abs(b - a))));
	// Transfer only between linked sheltered cells. Single-exit crests keep most of their height.
	float steep = smoothstep(6, 10, abs(b - a)) * smoothstep(3, 8, max(a, b));
	float mode = smoothstep(2, 3, BlanketShape.z);
	float bank = smoothstep(-1, 1, min(a, b)) * smoothstep(.10, .50, -high);
	float extra = mode * steep * bank * (routes == 1 ? .24 : 1);
	float rim = (1 - smoothstep(.05, .22, -high)) * smoothstep(2, 5, abs(rawSnow[k].x - rawSnow[l].x));
	weight = lerp(weight, .24, mode * rim);
	float sheltered = shelter * lerp(weight, .17, extra) * smoothstep(2, 8, abs(b - a)) * (b - a);
	const float windwardLimit = 1.0;
	float windward = smoothstep(3, 4, BlanketShape.z) * smoothstep(.05, .40, low);
	float shoulder = smoothstep(2, 6, max(a, b)) * smoothstep(6, 11, abs(b - a));
	float transfer = clamp(.12 * (b - a), -windwardLimit, windwardLimit);
	return sheltered + windward * shoulder * (routes == 1 ? .25 : 1) * transfer;
}
groupshared float relief[100];
groupshared uint mask[100];

float linked(int k, int offset, uint bit)
{
	return (mask[k] & bit) != 0 ? relief[k + offset] - relief[k] : 0;
}
// Cubic B-spline subdivision at even coordinates uses [1 6 1]/8.
// Suppressed links return their weight to the centre. Opposite corrections
// cancel on each open edge, including on half-cell rows and columns.
float4 subdivide(int k)
{
	float a = relief[k], b = relief[k + 1], c = relief[k + 10], d = relief[k + 11];
	float dx = linked(k, 1, 1) + linked(k, -1, 2);
	float dy = linked(k, 10, 4) + linked(k, -10, 8);
	float diag = linked(k, 11, 16) + linked(k, -11, 32) + linked(k, 9, 64) + linked(k, -9, 128);
	float4 base = float4(a, .5 * (a + b), .5 * (a + c), .25 * (a + b + c + d));
	float4 correction = float4((6 * (dx + dy) + diag) / 64,
		(dy + linked(k + 1, 10, 4) + linked(k + 1, -10, 8)) / 16,
		(dx + linked(k + 10, 1, 1) + linked(k + 10, -1, 2)) / 16, 0);
	return base + saturate(BlanketShape.w) * correction;
}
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
			float sum = shoulderPair(k, 1, 1, 2) + shoulderPair(k, -1, 2, 1) + shoulderPair(k, 14, 4, 8) + shoulderPair(k, -14, 8, 4);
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
				float sum = roundPair(k, t, 1, 1, 1, 2) + roundPair(k, t, -1, -1, 2, 1) + roundPair(k, t, 14, 12, 4, 8) + roundPair(k, t, -14, -12, 8, 4);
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
	float4 offsets = subdivide((local.y + 1) * 10 + local.x + 1);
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
