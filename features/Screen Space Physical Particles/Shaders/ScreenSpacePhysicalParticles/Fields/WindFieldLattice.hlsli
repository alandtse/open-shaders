#ifndef SSPP_FORCE_FIELD_LATTICE
#define SSPP_FORCE_FIELD_LATTICE

float WindFieldBlendWeight(float3 cells, uint3 dimensions)
{
	float3 border = min(cells, (float3)dimensions - cells);
	float3 inset = float3(dimensions.x >= 5, dimensions.y >= 5, dimensions.z >= 5) * 0.5f;
	float3 fade = min(2.0f, (float3)dimensions * 0.5f);
	float3 weight = saturate((border - inset) / max(fade, 0.5f));
	return min(weight.x, min(weight.y, weight.z));
}

#endif
