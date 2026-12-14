#ifndef SSPP_DEFERRED_PIXEL_OUTPUT_INCLUDED
#define SSPP_DEFERRED_PIXEL_OUTPUT_INCLUDED

// Deferred G-buffer MRT layout shared by the SSPP particle pixel shaders; the RTV order is GetDeferredTargetViews in Utils/DeferredTargets.h.
struct PixelOutput
{
	float4 Diffuse: SV_Target0;
	float4 MotionVectors: SV_Target1;
	float4 NormalGlossiness: SV_Target2;
	float4 Albedo: SV_Target3;
	float4 Specular: SV_Target4;
	float4 Reflectance: SV_Target5;
	float4 Masks: SV_Target6;
	float4 Masks2: SV_Target7;
};

#endif
