#ifndef __COLOR_MANAGEMENT_DEPENDENCY_HLSL__
#define __COLOR_MANAGEMENT_DEPENDENCY_HLSL__

#include "Common/Color.hlsli"
#include "Common/PreExposure.hlsli"

/** @brief Upstream's scene color contract expressed through the Color.hlsli transfer functions. */
namespace ColorManagement
{
#if defined(PSHADER) || defined(COMPUTESHADER) || defined(VERTEX_LIGHTING)
	float3 SRGBToWorking(float3 color)
	{
		return ENABLE_LL ? Color::DecodeAuthoredColor(color) : color;
	}

	float4 SRGBToWorking(float4 color)
	{
		return float4(SRGBToWorking(color.rgb), color.a);
	}

	float SceneToLinear(float sceneValue)
	{
		return Color::IrradianceToLinear(sceneValue);
	}

	float3 SceneToLinear(float3 sceneValue)
	{
		return Color::IrradianceToLinear(sceneValue);
	}

	float3 LinearToScene(float3 linearValue)
	{
		return Color::IrradianceToGamma(linearValue);
	}

	namespace SceneColor
	{
		float ScaleByLinear(float sceneColor, float linearScale)
		{
			return ENABLE_LL ? sceneColor * linearScale : abs(sceneColor) * Color::LinearToSkyrimGamma(linearScale);
		}

		float3 ScaleByLinear(float3 sceneColor, float linearScale)
		{
			return ENABLE_LL ? sceneColor * linearScale : abs(sceneColor) * Color::LinearToSkyrimGamma(linearScale);
		}

		float3 ScaleByLinear(float3 sceneColor, float3 linearScale)
		{
			return ENABLE_LL ? sceneColor * linearScale : abs(sceneColor) * Color::LinearToSkyrimGamma(linearScale);
		}

		float3 ScaleAndAddLinear(float3 sceneColor, float3 linearScale, float3 linearOffset)
		{
			return LinearToScene(SceneToLinear(sceneColor) * linearScale + linearOffset);
		}
	}
#endif
}

#endif
