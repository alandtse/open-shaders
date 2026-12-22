#include "Common/SnowTransportLayout.hlsli"
// Each smoothing pass consumes one halo cell on every side of the group.
static const int reliefWidth = 10, shoulderWidth = reliefWidth + 2, rawWidth = shoulderWidth + 2;
static const uint rawCount = rawWidth * rawWidth, shoulderCount = shoulderWidth * shoulderWidth;
static const uint reliefCount = reliefWidth * reliefWidth;
static const float2 crestRange = float2(6, 10), leeRange = float2(.05, .15);
static const int eastStep = 1, northStep = reliefWidth, northEastStep = reliefWidth + 1, northWestStep = reliefWidth - 1;
static const int rawGridOffset = 3, reliefGridOffset = 1;
static const int shoulderRawInset = 1, reliefRawInset = 2;
static const float2 crestSpreadRange = float2(7, 10);
static const float insideBaseWeight = .13, crestInsideWeight = .11;
static const float2 pairLeeRange = float2(.05, .14), pairDiffRange = float2(1, 5);
static const float pairWeight = .22, pairLeeDrop = .16, pairWindwardWeight = .24;
static const float2 smoothingShelterRange = float2(.05, .20), ridgeHeightRange = float2(0, 7), ridgeSlopeRange = float2(8, 13);
static const float ridgeSingleWeight = .96, ridgeDoubleWeight = .71, ridgeDefaultWeight = .24;
static const float2 roundShelterRange = float2(.05, .23);
static const float roundWeight = .21, roundWeightDrop = .09, roundRidgeBase = .55, roundRidgeSlope = .45, ridgeSlopeDamp = .76;
static const float2 steepHeightRange = float2(3, 8), roundingModeRange = float2(2, 3);
static const float2 bankHeightRange = float2(-1, 1), bankShelterRange = float2(.10, .50);
static const float bankSingleWeight = .24, rimWeight = .24, bankExtraWeight = .17;
static const float2 rimShelterRange = float2(.05, .22), rimDiffRange = float2(2, 5), shelteredDiffRange = float2(2, 8);
static const float2 windwardRoundingModeRange = float2(3, 4), windwardExposureRange = float2(.05, .40);
static const float2 windwardHeightRange = float2(2, 6), windwardDiffRange = float2(6, 11);
static const float windwardRate = .12, windwardSingleWeight = .25;
static const float centreCrossWeight = 6, centreDivisor = 64, axisDivisor = 16;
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
	float inside = lerp(insideBaseWeight, crestInsideWeight * smoothstep(crestSpreadRange.x, crestSpreadRange.y, abs(a.x - b.x)), crest);
	float lee = smoothstep(leeRange.x, leeRange.y, -high);
	float weight = smoothstep(pairLeeRange.x, pairLeeRange.y, -low) * lerp(pairWeight - pairLeeDrop * lee, lerp(pairWindwardWeight, inside, lee), shape) * (1 - smoothstep(leeRange.x, leeRange.y, high));
	float d = b.x - a.x;
	return weight * smoothstep(pairDiffRange.x, pairDiffRange.y, abs(d)) * d;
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
	float shelter = smoothstep(smoothingShelterRange.x, smoothingShelterRange.y, -low) * (1 - smoothstep(smoothingShelterRange.x, smoothingShelterRange.y, high));
	uint routes = countbits(rawMask[b > a ? l : k] & STCardinalLinkMask);
	float ridge = (routes == 1 ? ridgeSingleWeight : routes == 2 ? ridgeDoubleWeight :
																   ridgeDefaultWeight) *
	              smoothstep(ridgeHeightRange.x, ridgeHeightRange.y, max(a, b));
	float weight = (roundWeight - roundWeightDrop * smoothstep(roundShelterRange.x, roundShelterRange.y, -high)) * (1 - ridge * (roundRidgeBase + roundRidgeSlope * smoothstep(smoothingShelterRange.x, smoothingShelterRange.y, -high)) * (1 - ridgeSlopeDamp * smoothstep(ridgeSlopeRange.x, ridgeSlopeRange.y, abs(b - a))));
	// Transfer only between linked sheltered cells. Single-exit crests keep most of their height.
	float steep = smoothstep(crestRange.x, crestRange.y, abs(b - a)) * smoothstep(steepHeightRange.x, steepHeightRange.y, max(a, b));
	float mode = smoothstep(roundingModeRange.x, roundingModeRange.y, modeLevel);
	float bank = smoothstep(bankHeightRange.x, bankHeightRange.y, min(a, b)) * smoothstep(bankShelterRange.x, bankShelterRange.y, -high);
	float extra = mode * steep * bank * (routes == 1 ? bankSingleWeight : 1);
	float rim = (1 - smoothstep(rimShelterRange.x, rimShelterRange.y, -high)) * smoothstep(rimDiffRange.x, rimDiffRange.y, abs(rawSnow[k].x - rawSnow[l].x));
	weight = lerp(weight, rimWeight, mode * rim);
	float sheltered = shelter * lerp(weight, bankExtraWeight, extra) * smoothstep(shelteredDiffRange.x, shelteredDiffRange.y, abs(b - a)) * (b - a);
	const float windwardLimit = 1.0;
	float windward = smoothstep(windwardRoundingModeRange.x, windwardRoundingModeRange.y, modeLevel) * smoothstep(windwardExposureRange.x, windwardExposureRange.y, low);
	float shoulder = smoothstep(windwardHeightRange.x, windwardHeightRange.y, max(a, b)) * smoothstep(windwardDiffRange.x, windwardDiffRange.y, abs(b - a));
	float transfer = clamp(windwardRate * (b - a), -windwardLimit, windwardLimit);
	return sheltered + windward * shoulder * (routes == 1 ? windwardSingleWeight : 1) * transfer;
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
	bool east = linked(k, eastStep, eastLink, westLink), north = linked(k, northStep, northLink, southLink);
	float b = east ? relief[k + eastStep] : a;
	float c = north ? relief[k + northStep] : a;
	float d = linked(k, northEastStep, northEastLink, southWestLink) ? relief[k + northEastStep] : a;
	float dx = b - a + difference(k, -eastStep, westLink, eastLink);
	float dy = c - a + difference(k, -northStep, southLink, northLink);
	float diag = d - a + difference(k, -northEastStep, southWestLink, northEastLink) + difference(k, northWestStep, northWestLink, southEastLink) + difference(k, -northWestStep, southEastLink, northWestLink);
	float4 base = float4(a, .5 * (a + b), .5 * (a + c), .25 * (a + b + c + d));
	float centre = (centreCrossWeight * (dx + dy) + diag) / centreDivisor;
	float horizontal = (dy + difference(k + eastStep, northStep, northLink, southLink) + difference(k + eastStep, -northStep, southLink, northLink)) / axisDivisor;
	float vertical = (dx + difference(k + northStep, eastStep, eastLink, westLink) + difference(k + northStep, -eastStep, westLink, eastLink)) / axisDivisor;
	return base + rounding * float4(centre, east ? horizontal : centre, north ? vertical : centre, 0);
}
