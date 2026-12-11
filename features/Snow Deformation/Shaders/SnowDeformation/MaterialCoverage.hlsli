#ifndef __SNOW_DEFORMATION_MATERIAL_COVERAGE_HLSLI__
#define __SNOW_DEFORMATION_MATERIAL_COVERAGE_HLSLI__

#include "SnowDeformation/Surface.hlsli"

#ifndef SD_MATERIAL_REGISTER0
#	define SD_MATERIAL_REGISTER0 t7
#	define SD_MATERIAL_REGISTER1 t8
#	define SD_MATERIAL_TOPOLOGY_REGISTER t9
#endif
Texture2D<float4> MaterialWeights0 : register(SD_MATERIAL_REGISTER0);
Texture2D<float4> MaterialWeights1 : register(SD_MATERIAL_REGISTER1);
Texture2D<float4> MaterialTopology : register(SD_MATERIAL_TOPOLOGY_REGISTER);

struct SDMaterial
{
	float4 first;
	float4 second;
	float valid;
};

SDMaterial SDMaterialAt(float2 relative, float enabled, SamplerState materialSampler)
{
	SDMaterial result = (SDMaterial)0;
	result.second.w = 1.0;
	if (enabled < 0.5 || any(relative < 0.0) || any(relative >= 16384.0))
		return result;
	const float2 quad = floor(relative / 2048.0);
	const float2 grid = (relative - quad * 2048.0) / 128.0;
	const float2 uv = (quad * 17.0 + clamp(grid, 0.0, 16.0) + 0.5) / 136.0;
	const int2 cell = (int2)min(floor(grid), 15.0);
	const int2 origin = (int2)quad * 17 + cell;
	const float2 f = saturate(grid - cell);
	const uint diagonal = (uint)round(MaterialTopology.Load(int3(origin, 0)).x * 255.0);
	float4 first, second;
	if (diagonal == 1u || diagonal == 2u) {
		float4 w;
		if (diagonal == 1u)
			w = f.x >= f.y ? float4(1.0 - f.x, f.x - f.y, 0.0, f.y) : float4(1.0 - f.y, 0.0, f.y - f.x, f.x);
		else
			w = f.x + f.y <= 1.0 ? float4(1.0 - f.x - f.y, f.x, f.y, 0.0) : float4(0.0, 1.0 - f.y, 1.0 - f.x, f.x + f.y - 1.0);
		first = MaterialWeights0.Load(int3(origin, 0)) * w.x + MaterialWeights0.Load(int3(origin + int2(1, 0), 0)) * w.y + MaterialWeights0.Load(int3(origin + int2(0, 1), 0)) * w.z + MaterialWeights0.Load(int3(origin + 1, 0)) * w.w;
		second = MaterialWeights1.Load(int3(origin, 0)) * w.x + MaterialWeights1.Load(int3(origin + int2(1, 0), 0)) * w.y + MaterialWeights1.Load(int3(origin + int2(0, 1), 0)) * w.z + MaterialWeights1.Load(int3(origin + 1, 0)) * w.w;
	} else {
		// Healed quads deliberately use the same bilinear interpolation as LandscapeSeams.
		first = MaterialWeights0.SampleLevel(materialSampler, uv, 0);
		second = MaterialWeights1.SampleLevel(materialSampler, uv, 0);
	}
	const float sum = dot(first, 1.0) + dot(second, 1.0);
	if (sum > 0.001) {
		result.first = first / sum;
		result.second = second / sum;
		result.valid = 1.0;
	}
	return result;
}

float SDMaterialWeight(SDMaterial material, uint kind)
{
	return kind < 4u ? material.first[kind & 3u] : material.second[kind & 3u];
}

// Grid stores height scale, obstruction-limited height and procedural coverage.
float SDBlanketHeight(float4 data, SDMaterial material)
{
	return material.valid * min(data.x * max(material.first.x, saturate(data.z)), data.y);
}

// Periodic over the 8192-unit blanket torus: draw, update and probe stages
// can use their existing wrapped or absolute world positions interchangeably.
float SDBlanketHash(int2 cell, int mask)
{
	const uint2 q = uint2(cell & mask) * uint2(1597334673u, 3812015801u);
	uint n = q.x ^ q.y;
	n = (n ^ (n >> 16u)) * 2246822519u;
	n ^= n >> 13u;
	return (n >> 8u) * (1.0 / 16777216.0);
}

float SDBlanketNoise(float2 p, int mask)
{
	const int2 cell = int2(floor(p));
	float2 f = frac(p);
	f = f * f * (3.0 - 2.0 * f);
	return 2.0 * lerp(lerp(SDBlanketHash(cell, mask), SDBlanketHash(cell + int2(1, 0), mask), f.x),
		lerp(SDBlanketHash(cell + int2(0, 1), mask), SDBlanketHash(cell + 1, mask), f.x), f.y) - 1.0;
}

// Shape initial snow before stamps, not remaining snow after stamps.
// Coverage (not the configured maximum height) controls where holes occur.
// Fully covered snow retains the original thickness, including obstruction limits.
float SDInitialBlanketHeight(float coverage, float potential, float2 worldPosition)
{
	// Two dyadic octaves: the existing blanket cell and twice that cell.
	// Normalize their amplitudes to a unit-range threshold. The finer
	// amplitude also defines the end margins; the coarse amplitude defines
	// the smooth physical transition width.
	static const float octaveRatio = 0.5;
	static const float coarseAmplitude = 0.5 / (1.0 + octaveRatio);
	static const float fineAmplitude = coarseAmplitude * octaveRatio;
	static const float minThreshold = fineAmplitude;
	static const float maxThreshold = 1.0 - fineAmplitude;
	[branch] if (potential <= 0.0 || coverage <= minThreshold)
		return 0.0;
	[branch] if (coverage >= 1.0)
		return potential;

	// Use the same toroidal coordinates for draw and compute readers.
	const float2 cellPosition = frac(worldPosition / (BLANKET_CELL * BLANKET_TEXELS)) * BLANKET_TEXELS;
	const float coarse = SDBlanketNoise(cellPosition * octaveRatio, (BLANKET_TEXELS / 2) - 1);
	const float coarseThreshold = 0.5 + coarseAmplitude * coarse;
	const float low = clamp(coarseThreshold - fineAmplitude, minThreshold, maxThreshold);
	const float high = clamp(coarseThreshold + fineAmplitude, minThreshold, maxThreshold);
	[branch] if (coverage <= low)
		return 0.0;
	[branch] if (coverage >= min(high + coarseAmplitude, 1.0))
		return potential;

	// Warp the existing fine octave by half a fine cell, proportional to
	// the coarse result. A half-cell phase avoids aligned lattice corners.
	const float2 warped = cellPosition + octaveRatio * (1.0 + coarse * float2(1.0, -1.0));
	const float fine = SDBlanketNoise(warped, BLANKET_TEXELS - 1);
	const float threshold = clamp(coarseThreshold + fineAmplitude * fine, minThreshold, maxThreshold);
	return potential * smoothstep(threshold, min(threshold + coarseAmplitude, 1.0), coverage);
}

#endif
