#include "Common/ReverseZ.hlsli"
#include "Common/SharedData.hlsli"
#include "NRD/Eye.hlsli"
#include "NRD/NRDReblurSH.hlsli"

Texture2D<unorm float3> AlbedoTexture : register(t0);
#include "NRD/OpenShadersRadiance.hlsli"
// 24/32-bit depth: TerrainBlending ON -> R32_FLOAT (no unorm),
// OFF -> R24_UNORM_X8_TYPELESS game depth (unorm).
Texture2D<float> DepthTexture : register(t2);

Texture2D<float4> SsgiTexture : register(t3);
#if defined(SSGI_SH)
Texture2D<float4> SsgiSH1Texture : register(t4);
#endif
Texture2D<float3> MasksTexture : register(t5);

RWTexture2D<float4> MainRW : register(u0);

// Both REBLUR diffuse formats store the integrated illumination in SH0/base.
float4 LoadSSGIPacked(uint2 pixCoord) { return SsgiTexture[pixCoord]; }
#include "NRD/DiffuseComposite.hlsli"

[numthreads(8, 8, 1)] void main(uint3 dispatchID : SV_DispatchThreadID) {
	if (any(dispatchID.xy >= uint2(NRDPortActiveWidth, NRDPortActiveHeight)) || (SharedData::ssgiSettings.EnableIL & (1u << NRDPortEye)) == 0)
		return;

	float depth = DepthTexture[dispatchID.xy];
	if (abs(depth - FrameBuffer::FarPlaneDepth()) <= 1e-6)
		return;

	// Zero hit distance is the raw tracer's skipped-sample sentinel, not black light.
	if ((SharedData::ssgiSettings.RawDiffuse & (1u << NRDPortEye)) != 0 && SsgiTexture[dispatchID.xy].w <= 0.0)
		return;

	const int2 maxCoord = int2(NRDPortActiveWidth, NRDPortActiveHeight) - 1;
	const float3 indirect = NRDDiffuseContribution(dispatchID.xy, int2(0, 0), maxCoord, 1u << NRDPortEye, NRDPortILSaturation);
	// Keep the diffuse-composited color available to SSR. The final composite
	// separates this same contribution before applying AO to native lighting.
	float4 mainColor = MainRW[dispatchID.xy + uint2(NRDPortOffsetX, 0)];
	float3 linDiffuseColor = NRDPort::SceneToLinear(mainColor.xyz);
	linDiffuseColor += indirect;
	MainRW[dispatchID.xy + uint2(NRDPortOffsetX, 0)] = float4(NRDPort::LinearToScene(linDiffuseColor), mainColor.a);
}
