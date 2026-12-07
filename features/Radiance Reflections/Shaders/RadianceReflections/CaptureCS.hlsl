// Keeps this frame's composited scene (after the deferred composite: direct light, GI, specular
// and these reflections) at work resolution, in linear light, for the next frame's prep to
// reflect. Reflecting the finished image instead of the lit diffuse target makes a reflected
// surface look like the surface itself does on screen.

#include "Common/ColorManagement.hlsli"
#include "Common/PreExposure.hlsli"
#include "RadianceReflections/Common.hlsli"

Texture2D<float4> SrcScene : register(t0);

RWTexture2D<float4> OutScene : register(u0);

[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID) {
	if (any(dtid.xy >= WorkSize))
		return;
	const float2 fullUV = (dtid.xy + 0.5) * RcpWorkSize * FullUVScale;
	const float3 scene = ColorManagement::SceneToLinear(PreExposure::Decode(SrcScene.SampleLevel(samplerLinearClamp, fullUV, 0).rgb));
	OutScene[dtid.xy] = float4(min(max(scene, 0), 65504.0), 1);
}
