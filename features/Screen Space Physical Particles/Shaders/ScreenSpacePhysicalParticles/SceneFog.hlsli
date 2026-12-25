#ifndef SSPP_SCENE_FOG_INCLUDED
#define SSPP_SCENE_FOG_INCLUDED

#include "Common/ColorManagement.hlsli"
#include "Common/Math.hlsli"

#if !defined(VSHADER)
// Vanilla distance fog for particle draws, from the values SceneFog::Read uploads.
namespace SSPPSceneFog
{
	float Amount(float distanceToCamera, float4 parameters)
	{
		return min(parameters.w, pow(saturate(distanceToCamera * parameters.y - parameters.x), max(parameters.z, EPSILON_DOT_CLAMP)));
	}

	float3 FogColor(float amount, float3 nearColor, float3 farColor)
	{
		return lerp(ColorManagement::SRGBToWorking(nearColor), ColorManagement::SRGBToWorking(farColor), amount);
	}

	float3 Apply(float3 color, float amount, float3 nearColor, float3 farColor)
	{
		return lerp(color, FogColor(amount, nearColor, farColor), amount);
	}
}
#endif

#endif
