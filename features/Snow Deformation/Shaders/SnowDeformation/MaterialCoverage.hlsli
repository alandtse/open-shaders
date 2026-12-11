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
		uint omitted;
		if (diagonal == 1u) {
			const bool lower = f.x >= f.y;
			w = lower ? float4(1.0 - f.x, f.x - f.y, 0.0, f.y) : float4(1.0 - f.y, 0.0, f.y - f.x, f.x);
			omitted = lower ? 2u : 1u;
		} else {
			const bool lower = f.x + f.y <= 1.0;
			w = lower ? float4(1.0 - f.x - f.y, f.x, f.y, 0.0) : float4(0.0, 1.0 - f.y, 1.0 - f.x, f.x + f.y - 1.0);
			omitted = lower ? 3u : 0u;
		}
		// Each triangle has exactly one unused corner. Keep the other
		// three in the original accumulation order (00, 10, 01, 11).
		const uint3 v = uint3(omitted == 0u ? 1u : 0u, omitted <= 1u ? 2u : 1u, omitted <= 2u ? 3u : 2u);
		const int3 p0 = int3(origin + int2(v.x & 1u, v.x >> 1u), 0);
		const int3 p1 = int3(origin + int2(v.y & 1u, v.y >> 1u), 0);
		const int3 p2 = int3(origin + int2(v.z & 1u, v.z >> 1u), 0);
		const float3 weights = float3(w[v.x], w[v.y], w[v.z]);
		first = MaterialWeights0.Load(p0) * weights.x + MaterialWeights0.Load(p1) * weights.y + MaterialWeights0.Load(p2) * weights.z;
		second = MaterialWeights1.Load(p0) * weights.x + MaterialWeights1.Load(p1) * weights.y + MaterialWeights1.Load(p2) * weights.z;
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
					 lerp(SDBlanketHash(cell + int2(0, 1), mask), SDBlanketHash(cell + 1, mask), f.x), f.y) -
	       1.0;
}

// Shape initial snow before stamps, not remaining snow after stamps.
// Coverage (not the configured maximum height) controls where holes occur.
// Fully covered snow retains the original thickness, including obstruction limits.
float SDInitialBlanketHeight(float coverage, float potential, float2 cellPosition)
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
	[branch] if (potential <= 0.0 || coverage <= minThreshold) return 0.0;
	[branch] if (coverage >= 1.0) return potential;

	// The caller passes the same wrapped cell used for the blanket texture.
	const float coarse = SDBlanketNoise(cellPosition * octaveRatio, (BLANKET_TEXELS / 2) - 1);
	const float coarseThreshold = 0.5 + coarseAmplitude * coarse;
	const float low = clamp(coarseThreshold - fineAmplitude, minThreshold, maxThreshold);
	const float high = clamp(coarseThreshold + fineAmplitude, minThreshold, maxThreshold);
	[branch] if (coverage <= low) return 0.0;
	[branch] if (coverage >= min(high + coarseAmplitude, 1.0)) return potential;

	// Warp the existing fine octave by half a fine cell, proportional to
	// the coarse result. A half-cell phase avoids aligned lattice corners.
	const float2 warped = cellPosition + octaveRatio * (1.0 + coarse * float2(1.0, -1.0));
	const float fine = SDBlanketNoise(warped, BLANKET_TEXELS - 1);
	const float threshold = clamp(coarseThreshold + fineAmplitude * fine, minThreshold, maxThreshold);
	return potential * smoothstep(threshold, min(threshold + coarseAmplitude, 1.0), coverage);
}

#endif
