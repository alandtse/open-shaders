#ifndef SSPP_COLOR_COMPAT_INCLUDED
#define SSPP_COLOR_COMPAT_INCLUDED

#include "Common/Color.hlsli"

#if !defined(VSHADER)
namespace SSPPColor
{
	static const float BRDFScale = ENABLE_LL ? Math::INV_PI : 1.0;

	float3 LinearSRGBToWorking(float3 color)
	{
		return Color::GamutTransform(color);
	}

	float3 ToSceneTarget(float3 color, uint sceneGammaTarget)
	{
		return ENABLE_LL && sceneGammaTarget != 0 ? Color::SceneLinearToGamma(color) : color;
	}
}
#endif

#endif
