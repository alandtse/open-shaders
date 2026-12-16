#ifndef PHYSICAL_SNOW_TERMINAL
#define PHYSICAL_SNOW_TERMINAL
static const uint SnowArgRecordCountOffset = 16u;

struct SnowTerminal
{
	float4 PositionBirth;
	float4 NormalLifetime;
	float4 Appearance;
};
#endif
