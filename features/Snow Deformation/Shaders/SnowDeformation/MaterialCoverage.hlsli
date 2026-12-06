#ifndef __SNOW_DEFORMATION_MATERIAL_COVERAGE_HLSLI__
#define __SNOW_DEFORMATION_MATERIAL_COVERAGE_HLSLI__

#ifndef SD_MATERIAL_REGISTER0
# define SD_MATERIAL_REGISTER0 t7
# define SD_MATERIAL_REGISTER1 t8
# define SD_MATERIAL_TOPOLOGY_REGISTER t9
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

#endif
