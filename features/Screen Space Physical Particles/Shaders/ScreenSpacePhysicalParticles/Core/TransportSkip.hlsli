#include "Common/SnowTransportLayout.hlsli"
static const float STSkipped = -8;
static const float STSkipLifetime = .145;
static const float STSkipSeparation = .35;
static const float STSkipChance = .085;
static const float STSkipSeed = 83.73;
static const float STMinBounceSpeed = 12;
static const float STBounceNormal = .82;
static const float STTangentRetention = .54;
static const float STReboundFraction = .26;
static const float2 STReboundSpeed = float2(6, 20);

bool STSkip(float seed, float normalZ, float approach, float previousContact)
{
	return seed < STSoftGrainStart && frac(seed * STSkipSeed) < STSkipChance && normalZ > STBounceNormal && approach > STMinBounceSpeed && previousContact != STSkipped;
}
float3 STRebound(float3 v, float3 n)
{
	float inward = dot(v, n);
	return (v - inward * n) * STTangentRetention + n * clamp(-inward * STReboundFraction, STReboundSpeed.x, STReboundSpeed.y);
}
