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
	// Decode each scene texel before averaging in linear light.
	uint2 radianceSize;
	SrcScene.GetDimensions(radianceSize.x, radianceSize.y);
	const uint2 radianceExtent = min(radianceSize, FullSize);
	float3 scene = 0;
	[unroll] for (uint k = 0; k < 4; ++k)
	{
		const uint2 tap = min(dtid.xy * 2 + uint2(k & 1, k >> 1), radianceExtent - 1);
		scene += Color::SceneGammaToLinear(PreExposure::Decode(SrcScene.Load(int3(tap, 0)).rgb));
	}
	scene *= 0.25;
	OutScene[dtid.xy] = float4(min(max(scene, 0), 65504.0), 1);
}
