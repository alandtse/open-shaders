#ifndef __SNOW_DEFORMATION_NOISE_HLSLI__
#define __SNOW_DEFORMATION_NOISE_HLSLI__

#include "Common/Random.hlsli"

uint4 SDCellSeed(Random::NoiseCell cell)
{
	return uint4(cell.x) * 1597334673u ^ uint4(cell.y) * 3812015801u;
}

float SDFootprintNoise(float2 position)
{
	const Random::NoiseCell cell = Random::ValueNoiseCell(position);
	uint4 n = SDCellSeed(cell) * 1597334673u;
	n ^= n >> 15;
	return Random::BlendNoiseCell(float4(n * 2246822519u) * (1.0 / 4294967296.0), cell.weight);
}

float SDBlanketNoise(float2 position, int mask)
{
	const Random::NoiseCell cell = Random::ValueNoiseCell(position, mask);
	uint4 n = SDCellSeed(cell);
	n = (n ^ (n >> 16)) * 2246822519u;
	n ^= n >> 13;
	return Random::BlendNoiseCell(float4(n >> 8) * (1.0 / 16777216.0), cell.weight);
}

#endif
