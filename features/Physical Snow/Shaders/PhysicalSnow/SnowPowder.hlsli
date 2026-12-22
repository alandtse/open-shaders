#ifndef SNOW_TRANSPORT_GRAINS
#define SNOW_TRANSPORT_GRAINS
#include "Common/SnowTransportLayout.hlsli"
static const float STFragmentStart = .70;
static const float STPuffOpacity = .135;
static const float STOpacitySeed = 53.87;
static const float STShapeSeed = 91.73;
static const float STTileSeed = 113.17;
static const float STWispSeed = 73.19;
static const float STPhaseSeed = 97.13;
static const float STFadeInSeconds = .065;
static const float STFadeOutStart = .52;
static const uint STTileCount = 16;
static const float2 STOpacityGainRange = float2(.72, 1.04);
static const float STSoftGrainRadiusScale = 1.28, STSoftGrainRiseScale = .82, STSoftGrainDriftScale = .89;
static const float STPuffRadiusScale = 2.68, STPuffRiseScale = .78;
static const float STFragmentRiseBase = .86, STFragmentRiseSpread = .38;
static const float STEdgeSkew = .31, STEdgeSkewOffset = .15, STEdgeHeightBase = 1.04, STEdgeHeightSpread = .42;
static const float STEdgeWidthScale = 1.09;
static const float STBevelASlopeX = .81, STBevelASlopeY = .74, STBevelATiltY = .13;
static const float STBevelBSlopeX = .72, STBevelBSlopeY = .87, STBevelBTiltX = .14;
static const float STSilhouetteRadiusScale = .94;
static const float STFragmentEdgeStart = .34, STSoftGrainEdgeStart = .54, STGrainEdgeEnd = .89;
static const float STFacetShadeStrength = .29, STFacetShadeSlope = .45;
static const float STPercentToFraction = .01;
static const float STWispWaveFrequency = 4.7, STWispWavePhaseRate = 3.8;
static const float STWispCurlFrequency = 8.3, STWispCurlPhaseRate = 5.2;
static const float STWispWaveAmplitude = .09, STWispWaveGrowth = .09;
static const float STWispWidthBase = .38, STWispWidthWave = .10, STWispWidthLife = .10, STWispWidthTaper = .12;
static const float STWispThreadCentre = .28, STWispThreadCurl = .12, STWispThreadHalfWidth = .19;
static const float STWispTailCentre = .24, STWispTailWave = .09, STWispTailHalfWidth = .24;
static const float STWispFadeStartX = .14, STWispFadeStartY = .68;
static const float STWispCoreWeight = .78, STWispThreadWeight = .32, STWispTailWeight = .23;
static const float STWispCurlShadeBase = .86, STWispCurlShadeGain = .14;

uint STGrainType(float sampleValue) { return sampleValue < STFragmentStart ? 0u : (sampleValue < STSoftGrainStart ? 1u : 2u); }
void STGrainBirth(float sampleValue, inout float radius, inout float opacity, inout float3 velocity)
{
	uint kind = STGrainType(sampleValue);
	opacity *= lerp(STOpacityGainRange.x, STOpacityGainRange.y, frac(sampleValue * STOpacitySeed));
	if (kind == 1u) {
		radius *= STSoftGrainRadiusScale;
		velocity.z *= STSoftGrainRiseScale;
		velocity.xy *= STSoftGrainDriftScale;
	} else if (kind == 2u) {
		radius *= STPuffRadiusScale;
		opacity *= STPuffOpacity;
		velocity.z *= STPuffRiseScale;
	} else {
		velocity.z *= STFragmentRiseBase + sampleValue * STFragmentRiseSpread;
	}
}
float STPowderAlpha(float seconds, float life)
{
	float onset = smoothstep(0.0, STFadeInSeconds, seconds);
	return onset * (1.0 - smoothstep(STFadeOutStart, 1.0, life));
}
float STPowderMask(float2 q, float sampleValue)
{
	uint kind = STGrainType(sampleValue);
	float seed = frac(sampleValue * STShapeSeed);
	// Unequal bevels and a slanted pair of faces break up the silhouette.
	if (kind < 2u) {
		float2 p = float2(q.x + (STEdgeSkew * seed - STEdgeSkewOffset) * q.y, q.y * (STEdgeHeightBase + STEdgeHeightSpread * seed));
		float edge = max(abs(p.x) * STEdgeWidthScale, abs(p.y));
		edge = max(edge, abs(STBevelASlopeX * p.x + STBevelASlopeY * p.y) + STBevelATiltY * p.y);
		edge = max(edge, abs(STBevelBSlopeX * p.x - STBevelBSlopeY * p.y) - STBevelBTiltX * p.x);
		edge = max(edge, length(q) * STSilhouetteRadiusScale);
		float face = 1 - smoothstep(kind == 0u ? STFragmentEdgeStart : STSoftGrainEdgeStart, STGrainEdgeEnd, edge);
		return face * saturate(1 - STFacetShadeStrength * abs(p.x + STFacetShadeSlope * p.y));
	}
	float rim = saturate(1 - dot(q, q));
	return rim * rim;
}
// Drift variants use the unchanging birth sample, never frame time or
// screen position. The snow atlas has sixteen independently padded cells.
uint STDriftTile(float seed) { return min(STTileCount - 1u, (uint)(frac(seed * STTileSeed) * STTileCount)); }
bool STWisp(float seed, uint percent) { return frac(seed * STWispSeed) < percent * STPercentToFraction; }
// A long, tapering stream with two offset filaments. Interior eddies
// advect downwind while the boundary fades to zero on all four sides.
float STWispMask(float2 q, float seed, float life)
{
	float x = q.x;
	float phase = frac(seed * STPhaseSeed) * Math::TAU;
	float wave = sin(x * STWispWaveFrequency + phase - STWispWavePhaseRate * life);
	float curl = sin(x * STWispCurlFrequency - phase - STWispCurlPhaseRate * life);
	float y = q.y - wave * (STWispWaveAmplitude + STWispWaveGrowth * life);
	float width = STWispWidthBase + STWispWidthWave * wave + STWispWidthLife * life - STWispWidthTaper * x;
	float core = saturate(1 - abs(y) / width);
	float thread = saturate(1 - abs(y - STWispThreadCentre - STWispThreadCurl * curl) / STWispThreadHalfWidth);
	float tail = saturate(1 - abs(y + STWispTailCentre + STWispTailWave * wave) / STWispTailHalfWidth);
	float fade = (1 - smoothstep(STWispFadeStartX, 1, abs(x))) * (1 - smoothstep(STWispFadeStartY, 1, abs(q.y)));
	return fade * (STWispCoreWeight * core * core + STWispThreadWeight * thread * thread + STWispTailWeight * tail * tail) * (STWispCurlShadeBase + STWispCurlShadeGain * curl);
}
#endif
