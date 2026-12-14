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

	float ParticleEffectMult()
	{
#	if defined(EFFECTS11)
		return SharedData::enbSettings.Enable ? SharedData::enbSettings.ParticleIntensity : 1.0;
#	else
		return 1.0;
#	endif
	}

	float3 EffectMult(float3 color)
	{
		return color;
	}

	float3 AdditiveEffect(float3 color, bool isFire)
	{
#	if defined(EFFECTS11)
		if (SharedData::enbSettings.Enable)
			color = isFire ? pow(abs(color), SharedData::enbSettings.FireCurve) * SharedData::enbSettings.FireIntensity :
			                 color * SharedData::enbSettings.LightSpriteIntensity;
#	endif
		return color;
	}

	float3 ToSceneTarget(float3 color, uint sceneGammaTarget)
	{
		return ENABLE_LL && sceneGammaTarget != 0 ? Color::SceneLinearToGamma(color) : color;
	}
}
#endif

#endif
