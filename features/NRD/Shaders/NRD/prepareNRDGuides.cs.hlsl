#include "Common/FrameBuffer.hlsli"
#include "Common/GBuffer.hlsli"
#include "Common/ReverseZ.hlsli"
#include "Common/SharedData.hlsli"
#include "NRD/Eye.hlsli"
#include "NRD/NRDReblurSH.hlsli"

Texture2D<float> srcDepth : register(t0);
Texture2D<float4> srcNormalRoughness : register(t1);

RWTexture2D<float> outViewZ : register(u0);
RWTexture2D<float4> outNormalRoughness : register(u1);

static const float kInvalidViewDepth = asfloat(0x7f7fffff);

float ScreenToViewDepth(float screenDepth)
{
	if (screenDepth == FrameBuffer::FarPlaneDepth())
		return kInvalidViewDepth;
#ifdef VR
	if (screenDepth == FrameBuffer::NearPlaneDepth())
		return kInvalidViewDepth;
#endif
	return SharedData::GetScreenDepth(screenDepth);
}

[numthreads(NRD_THREAD_GROUP_SIZE, NRD_THREAD_GROUP_SIZE, 1)] void main(uint2 dtid : SV_DispatchThreadID) {
	if (any(dtid >= uint2(NRDActiveWidth, NRDActiveHeight)))
		return;

	float depth = srcDepth[dtid];
	float viewZ = ScreenToViewDepth(depth);

	outViewZ[dtid] = viewZ;

	float4 normalGloss = srcNormalRoughness[dtid];
	float3 normalVS = GBuffer::DecodeNormal(normalGloss.xy);
	float3 normalWS = normalize(mul(FrameBuffer::CameraViewInverse[NRDEye], float4(normalVS, 0)).xyz);

	float roughness = 1.0 - normalGloss.z;

	outNormalRoughness[dtid] = NRD_FrontEnd_PackNormalAndRoughness(normalWS, roughness, 0.0);
}
