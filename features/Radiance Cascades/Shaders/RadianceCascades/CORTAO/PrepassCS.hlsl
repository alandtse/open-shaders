#include "Common/FrameBuffer.hlsli"
#include "Common/GBuffer.hlsli"
#include "Common/SharedData.hlsli"

#define CORTAO_HLSL 1
#define CORTAO_PERSPECTIVE_PROJECTION 1

#pragma warning(disable : 3203)
#include "RadianceCascades/CORTAO/CORTAOPrepass.hlsli"
#pragma warning(default : 3203)

cbuffer AOPerPass : register(b1)
{
	CORTAOPrepassParameters Params;
};

Texture2D<float> SrcDepth : register(t0);
Texture2D<float4> SrcNormalRoughness : register(t1);

RWTexture2D<uint> OutPacked0 : register(u0);
RWTexture2D<uint> OutPacked1 : register(u1);
RWTexture2D<uint> OutPacked2 : register(u2);
RWTexture2D<uint> OutPacked3 : register(u3);
RWTexture2D<uint> OutPacked4 : register(u4);
RWTexture2D<uint> OutPacked5 : register(u5);
RWTexture2D<uint> OutPacked6 : register(u6);
RWTexture2D<uint> OutPacked7 : register(u7);

float cortao_loadDepth(int2 pixelCoords)
{
	const float depth = SrcDepth[pixelCoords];
	return abs(depth - FrameBuffer::FarPlaneDepth()) > 1e-6 ? 1.0 / SharedData::GetScreenDepth(depth) : 0.0;
}

float3 cortao_loadNormal(int2 pixelCoords)
{
	const float3 normal = normalize(GBuffer::DecodeNormal(SrcNormalRoughness[pixelCoords].xy));
	return float3(normal.xy, -normal.z);
}

void cortao_writePackedData(int2 pixelCoords, int mipLevel, uint data)
{
	switch (mipLevel) {
	case 0:
		OutPacked0[pixelCoords] = data;
		break;
	case 1:
		OutPacked1[pixelCoords] = data;
		break;
	case 2:
		OutPacked2[pixelCoords] = data;
		break;
	case 3:
		OutPacked3[pixelCoords] = data;
		break;
	case 4:
		OutPacked4[pixelCoords] = data;
		break;
	case 5:
		OutPacked5[pixelCoords] = data;
		break;
	case 6:
		OutPacked6[pixelCoords] = data;
		break;
	default:
		OutPacked7[pixelCoords] = data;
		break;
	}
}

[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID) {
	cortao_prepass(dtid.xy, Params);
}
