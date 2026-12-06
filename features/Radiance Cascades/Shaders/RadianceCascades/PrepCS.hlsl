// Builds the half-resolution inputs: view depth + view normal, and lit radiance (mip 0).
// Mips of the radiance are generated afterwards by the runtime.

#include "Common/ColorManagement.hlsli"
#include "Common/GBuffer.hlsli"
#include "Common/PreExposure.hlsli"
#include "RadianceCascades/Common.hlsli"

Texture2D<float> SrcDepth : register(t0);
Texture2D<float4> SrcNormalRoughness : register(t1);
Texture2D<float4> SrcRadiance : register(t2);

RWTexture2D<float4> OutDepthNormal : register(u0);  // x: view z, yzw: view normal
RWTexture2D<float4> OutRadiance : register(u1);

[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID) {
	if (any(dtid.xy >= WorkSize))
		return;

	float2 uv = (dtid.xy + 0.5) * RcpWorkSize;
	float2 fullUV = uv * FullUVScale;

	float depth = SrcDepth.SampleLevel(samplerPointClamp, fullUV, 0);
	float viewZ = depth == FrameBuffer::FarPlaneDepth() ? 1e7 : SharedData::GetScreenDepth(depth);
	float3 normal = normalize(GBuffer::DecodeNormal(SrcNormalRoughness.SampleLevel(samplerPointClamp, fullUV, 0).xy));

	OutDepthNormal[dtid.xy] = float4(viewZ, normal);
	// The lit diffuse target is pre-exposed and in scene encoding; the cascades work in linear light.
	float3 sourceRadiance = PreExposure::Decode(SrcRadiance.SampleLevel(samplerLinearClamp, fullUV, 0).rgb);
	float3 radiance = ENABLE_LL ? Color::SceneGammaToLinear(sourceRadiance) : Color::RadianceToLinear(sourceRadiance);
	if (viewZ <= kMinViewDepth || viewZ > 1e6 || any(isnan(radiance)) || any(isinf(radiance)))
		radiance = 0;
	OutRadiance[dtid.xy] = float4(max(radiance, 0), 1);
}
