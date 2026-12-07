#include "Common/GBuffer.hlsli"

#define CORTAO_HLSL 1
#define CORTAO_PERSPECTIVE_PROJECTION 1
#define CORTAO_RAY_COUNT 16
#define CORTAO_OCCLUDER_LOOKUP_TABLE 1
#ifndef CORTAO_SAMPLE_COUNT
#	define CORTAO_SAMPLE_COUNT 12
#endif

#include "RadianceCascades/CORTAO/CORTAOMainPass.hlsli"

cbuffer AOPerPass : register(b1)
{
	uint4 PrepassParams;
	uint MipCount;
	uint3 _pad;
	CORTAOMainPassParameters Params;
};

Texture2D<uint> Packed : register(t0);
Texture2D<float4> SrcNormalRoughness : register(t1);
Texture3D<unorm float> OccluderLUT : register(t2);

RWTexture2D<unorm float> OutOcclusion : register(u0);

SamplerState samplerPointClamp : register(s0);

float3 cortao_loadNormal(int2 pixelCoords)
{
	const float3 normal = normalize(GBuffer::DecodeNormal(SrcNormalRoughness[pixelCoords].xy));
	return float3(normal.xy, -normal.z);
}

uint cortao_samplePackedData(float2 texCoords, float mipmap)
{
	const uint mip = (uint)clamp(mipmap + 0.5, 0.0, MipCount - 1.0);
	const uint2 size = max(cortao_getResolution(Params.packedResolution) >> mip, 1u);
	const int2 texel = (int2)floor(texCoords * size);
	return all((uint2)texel < size) ? Packed.Load(int3(texel, mip)) : 0u;
}

uint cortao_sampleOccluderLookupTable(float3 texCoords)
{
	return (uint)(OccluderLUT.SampleLevel(samplerPointClamp, texCoords, 0) * 65535.0 + 0.5);
}

void cortao_writeResult(int2 pixelCoords, float occlusion, float3 bentNormal, float3x3 tangentSpaceTransform, uint rayBits)
{
	OutOcclusion[pixelCoords] = occlusion;
}

uint2 Deinterleave(uint index)
{
	uint2 p = uint2(index, index) >> uint2(0, 1);
	p &= 0x5555u;
	p = (p ^ (p >> 1u)) & 0x3333u;
	p = (p ^ (p >> 2u)) & 0x0f0fu;
	p = (p ^ (p >> 4u)) & 0x00ffu;
	return p;
}

[numthreads(16, 16, 1)] void main(uint3 gid : SV_GroupID, uint groupIndex : SV_GroupIndex) {
	cortao_mainPass(gid.xy * 16 + Deinterleave(groupIndex), Params);
}
