// Each smoothing pass consumes one halo cell on every side of the group.
static const int reliefWidth = 10, shoulderWidth = reliefWidth + 2, rawWidth = shoulderWidth + 2;
static const uint rawCount = rawWidth * rawWidth, shoulderCount = shoulderWidth * shoulderWidth;
static const uint reliefCount = reliefWidth * reliefWidth;
static const float2 crestRange = float2(6, 10), leeRange = float2(.05, .15);
groupshared float2 rawSnow[rawCount];
groupshared uint rawMask[rawCount];
groupshared float shoulders[shoulderCount];

float shoulderPair(int k, int offset, uint bit, uint reverseBit, float shape)
{
	int l = k + offset;
	if (!(rawMask[k] & bit) || !(rawMask[l] & reverseBit))
		return 0;
	float2 a = rawSnow[k], b = rawSnow[l];
	float low = min(a.y, b.y), high = max(a.y, b.y);
	float crest = smoothstep(crestRange.x, crestRange.y, max(a.x, b.x));
	float inside = lerp(.13, .11 * smoothstep(7, 10, abs(a.x - b.x)), crest);
	float lee = smoothstep(leeRange.x, leeRange.y, -high);
	float weight = smoothstep(.05, .14, -low) * lerp(.22 - .16 * lee, lerp(.24, inside, lee), shape) * (1 - smoothstep(leeRange.x, leeRange.y, high));
	float d = b.x - a.x;
	return weight * smoothstep(1, 5, abs(d)) * d;
}
// Round linked slopes using the same pair correction from either end.
// Narrow crests give up less.
float roundPair(int k, int t, int rawOffset, int offset, uint bit, uint reverseBit, float modeLevel)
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
	float steep = smoothstep(crestRange.x, crestRange.y, abs(b - a)) * smoothstep(3, 8, max(a, b));
	float mode = smoothstep(2, 3, modeLevel);
	float bank = smoothstep(-1, 1, min(a, b)) * smoothstep(.10, .50, -high);
	float extra = mode * steep * bank * (routes == 1 ? .24 : 1);
	float rim = (1 - smoothstep(.05, .22, -high)) * smoothstep(2, 5, abs(rawSnow[k].x - rawSnow[l].x));
	weight = lerp(weight, .24, mode * rim);
	float sheltered = shelter * lerp(weight, .17, extra) * smoothstep(2, 8, abs(b - a)) * (b - a);
	const float windwardLimit = 1.0;
	float windward = smoothstep(3, 4, modeLevel) * smoothstep(.05, .40, low);
	float shoulder = smoothstep(2, 6, max(a, b)) * smoothstep(6, 11, abs(b - a));
	float transfer = clamp(.12 * (b - a), -windwardLimit, windwardLimit);
	return sheltered + windward * shoulder * (routes == 1 ? .25 : 1) * transfer;
}
groupshared float relief[reliefCount];
groupshared uint mask[reliefCount];

bool linked(int k, int offset, uint bit, uint reverseBit)
{
	return (mask[k] & bit) && (mask[k + offset] & reverseBit);
}
float difference(int k, int offset, uint bit, uint reverseBit)
{
	return linked(k, offset, bit, reverseBit) ? relief[k + offset] - relief[k] : 0;
}
// Return blocked weights to the owning node, including on half-cell edges.
float4 subdivide(int k, float rounding)
{
	float a = relief[k];
	bool east = linked(k, 1, 1, 2), north = linked(k, 10, 4, 8);
	float b = east ? relief[k + 1] : a;
	float c = north ? relief[k + 10] : a;
	float d = linked(k, 11, 16, 32) ? relief[k + 11] : a;
	float dx = b - a + difference(k, -1, 2, 1);
	float dy = c - a + difference(k, -10, 8, 4);
	float diag = d - a + difference(k, -11, 32, 16) + difference(k, 9, 64, 128) + difference(k, -9, 128, 64);
	float4 base = float4(a, .5 * (a + b), .5 * (a + c), .25 * (a + b + c + d));
	float centre = (6 * (dx + dy) + diag) / 64;
	float horizontal = (dy + difference(k + 1, 10, 4, 8) + difference(k + 1, -10, 8, 4)) / 16;
	float vertical = (dx + difference(k + 10, 1, 1, 2) + difference(k + 10, -1, 2, 1)) / 16;
	return base + rounding * float4(centre, east ? horizontal : centre, north ? vertical : centre, 0);
}
