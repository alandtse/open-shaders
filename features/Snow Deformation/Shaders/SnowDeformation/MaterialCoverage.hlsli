#ifndef __SNOW_DEFORMATION_MATERIAL_COVERAGE_HLSLI__
#define __SNOW_DEFORMATION_MATERIAL_COVERAGE_HLSLI__

#ifndef SD_MATERIAL_REGISTER0
# define SD_MATERIAL_REGISTER0 t7
# define SD_MATERIAL_REGISTER1 t8
#endif
Texture2D<float4> MaterialWeights0 : register(SD_MATERIAL_REGISTER0);
Texture2D<float4> MaterialWeights1 : register(SD_MATERIAL_REGISTER1);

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
	float4 first = MaterialWeights0.SampleLevel(materialSampler, uv, 0);
	float4 second = MaterialWeights1.SampleLevel(materialSampler, uv, 0);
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
