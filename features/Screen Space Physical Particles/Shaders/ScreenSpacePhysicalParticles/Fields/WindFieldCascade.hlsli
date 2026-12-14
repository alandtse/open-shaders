#ifndef SSPP_FORCE_FIELD_CASCADE
#define SSPP_FORCE_FIELD_CASCADE

#ifndef SSPP_FORCE_FIELD_EXTERNAL_CASCADES
Texture3D<float4> CascadeVelocity0 : register(t0);
Texture3D<float4> CascadeVelocity1 : register(t1);
Texture3D<float4> CascadeVelocity2 : register(t2);
Texture3D<float4> CascadeVelocity3 : register(t3);
Texture3D<uint> CascadeOccupancy0 : register(t4);
Texture3D<uint> CascadeOccupancy1 : register(t5);
Texture3D<uint> CascadeOccupancy2 : register(t6);
Texture3D<uint> CascadeOccupancy3 : register(t7);
#endif

uint3 CascadeVelocityDimensions(Texture3D<float4> cascade0, Texture3D<float4> cascade1,
	Texture3D<float4> cascade2, Texture3D<float4> cascade3, uint cascade)
{
	uint3 dimensions;
	if (cascade == 0)
		cascade0.GetDimensions(dimensions.x, dimensions.y, dimensions.z);
	else if (cascade == 1)
		cascade1.GetDimensions(dimensions.x, dimensions.y, dimensions.z);
	else if (cascade == 2)
		cascade2.GetDimensions(dimensions.x, dimensions.y, dimensions.z);
	else
		cascade3.GetDimensions(dimensions.x, dimensions.y, dimensions.z);
	return dimensions;
}

uint3 CascadeOccupancyDimensions(Texture3D<uint> cascade0, Texture3D<uint> cascade1,
	Texture3D<uint> cascade2, Texture3D<uint> cascade3, uint cascade)
{
	uint3 dimensions;
	if (cascade == 0)
		cascade0.GetDimensions(dimensions.x, dimensions.y, dimensions.z);
	else if (cascade == 1)
		cascade1.GetDimensions(dimensions.x, dimensions.y, dimensions.z);
	else if (cascade == 2)
		cascade2.GetDimensions(dimensions.x, dimensions.y, dimensions.z);
	else
		cascade3.GetDimensions(dimensions.x, dimensions.y, dimensions.z);
	return dimensions;
}

float3 LoadCascadeVelocity(Texture3D<float4> cascade0, Texture3D<float4> cascade1,
	Texture3D<float4> cascade2, Texture3D<float4> cascade3, uint cascade, int3 cell)
{
	if (cascade == 0)
		return cascade0.Load(int4(cell, 0)).xyz;
	if (cascade == 1)
		return cascade1.Load(int4(cell, 0)).xyz;
	if (cascade == 2)
		return cascade2.Load(int4(cell, 0)).xyz;
	return cascade3.Load(int4(cell, 0)).xyz;
}

float4 SampleCascadeVelocity(Texture3D<float4> cascade0, Texture3D<float4> cascade1,
	Texture3D<float4> cascade2, Texture3D<float4> cascade3, uint cascade,
	SamplerState samplerState, float3 uvw)
{
	if (cascade == 0)
		return cascade0.SampleLevel(samplerState, uvw, 0);
	if (cascade == 1)
		return cascade1.SampleLevel(samplerState, uvw, 0);
	if (cascade == 2)
		return cascade2.SampleLevel(samplerState, uvw, 0);
	return cascade3.SampleLevel(samplerState, uvw, 0);
}

bool LoadCascadeSolid(Texture3D<uint> cascade0, Texture3D<uint> cascade1,
	Texture3D<uint> cascade2, Texture3D<uint> cascade3, uint cascade, int3 cell)
{
	if (cascade == 0)
		return cascade0.Load(int4(cell, 0)) != 0;
	if (cascade == 1)
		return cascade1.Load(int4(cell, 0)) != 0;
	if (cascade == 2)
		return cascade2.Load(int4(cell, 0)) != 0;
	return cascade3.Load(int4(cell, 0)) != 0;
}

#ifndef SSPP_FORCE_FIELD_EXTERNAL_CASCADES
uint3 CascadeVelocityDimensions(uint cascade)
{
	return CascadeVelocityDimensions(CascadeVelocity0, CascadeVelocity1, CascadeVelocity2, CascadeVelocity3, cascade);
}

uint3 CascadeOccupancyDimensions(uint cascade)
{
	return CascadeOccupancyDimensions(CascadeOccupancy0, CascadeOccupancy1, CascadeOccupancy2, CascadeOccupancy3, cascade);
}

float3 LoadCascadeVelocity(uint cascade, int3 cell)
{
	return LoadCascadeVelocity(CascadeVelocity0, CascadeVelocity1, CascadeVelocity2, CascadeVelocity3, cascade, cell);
}

float4 SampleCascadeVelocity(uint cascade, SamplerState samplerState, float3 uvw)
{
	return SampleCascadeVelocity(CascadeVelocity0, CascadeVelocity1, CascadeVelocity2, CascadeVelocity3, cascade, samplerState, uvw);
}

bool LoadCascadeSolid(uint cascade, int3 cell)
{
	return LoadCascadeSolid(CascadeOccupancy0, CascadeOccupancy1, CascadeOccupancy2, CascadeOccupancy3, cascade, cell);
}
#endif

#endif
