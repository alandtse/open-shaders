#ifndef __SNOW_DEFORMATION_MATERIAL_COVERAGE_HLSLI__
#define __SNOW_DEFORMATION_MATERIAL_COVERAGE_HLSLI__

#include "SnowDeformation/Noise.hlsli"
#include "SnowDeformation/Surface.hlsli"
#define SD_BLANKET_SAMPLE_SCALE 4.0
#define SD_BLANKET_SAMPLE_INVERSE_SCALE 0.25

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

// A single return avoids FXC reporting an uninitialized height in the transport passes.
float SDInitialBlanketHeight(float coverage, float potential, float2 cellPosition)
{
	static const float octaveRatio = 0.5;
	static const float coarseAmplitude = 0.5 / (1.0 + octaveRatio);
	static const float fineAmplitude = coarseAmplitude * octaveRatio;
	static const float minThreshold = fineAmplitude;
	static const float maxThreshold = 1.0 - fineAmplitude;
	float result = 0.0;
	if (potential > 0 && coverage > minThreshold) {
		if (coverage >= 1.0)
			result = potential;
		else {
			// cellPosition must be wrapped to the blanket grid, or the hole pattern jumps.
			const float coarse = 2.0 * SDBlanketNoise(cellPosition * octaveRatio, (BLANKET_TEXELS / 2) - 1) - 1.0;
			const float coarseThreshold = 0.5 + coarseAmplitude * coarse;
			const float low = clamp(coarseThreshold - fineAmplitude, minThreshold, maxThreshold);
			const float high = clamp(coarseThreshold + fineAmplitude, minThreshold, maxThreshold);
			if (coverage > low) {
				if (coverage >= min(high + coarseAmplitude, 1.0))
					result = potential;
				else {
					const float2 warped = cellPosition + octaveRatio * (1.0 + coarse * float2(1.0, -1.0));
					const float fine = 2.0 * SDBlanketNoise(warped, BLANKET_TEXELS - 1) - 1.0;
					const float threshold = clamp(coarseThreshold + fineAmplitude * fine, minThreshold, maxThreshold);
					result = potential * smoothstep(threshold, min(threshold + coarseAmplitude, 1.0), coverage);
				}
			}
		}
	}
	return result;
}

#endif
