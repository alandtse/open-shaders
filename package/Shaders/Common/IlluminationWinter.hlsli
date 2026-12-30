#ifndef ILLUMINATION_WINTER_HLSLI
#define ILLUMINATION_WINTER_HLSLI

#include "Common/IlluminationMaterialFlags.hlsli"
#include "DX12NativeScene/NativeIce.hlsli"

namespace IlluminationWinter
{
	float3 ReflectanceToWorking(float3 albedo)
	{
		return Color::LinearToPBRMaterial(Color::DiffuseToWorking(albedo, true));
	}

	void ApplyIce(inout MaterialProperties material, inout float3 normal, float3 position, float distanceToCamera, float coverage)
	{
		const float2 roughness = float2(0.055f, 0.23f);
		const float iceF0 = 0.035f;
		float noise;
		const float3 ice = NativeIceReflectance(normal, position, distanceToCamera, coverage, noise);
		material.BaseColor = lerp(material.BaseColor, ReflectanceToWorking(ice), coverage * kIceTintStrength);
		material.Roughness = lerp(material.Roughness, lerp(roughness.x, roughness.y, noise), coverage);
		material.F0 = lerp(material.F0, iceF0, coverage);
	}

	void Apply(inout MaterialProperties material, inout float3 normal, float3 relativePosition, uint eyeIndex, float painted, float weather)
	{
		const float3 position = relativePosition + FrameBuffer::CameraPosAdjust[eyeIndex].xyz;
		const float footprint = NativeProceduralFootprint(ddx(relativePosition), ddy(relativePosition));
		const float coverage = saturate(painted + (1.0f - painted) * weather);
		[branch] if ((Permutation::ExtraFeatureDescriptor & kIlluminationIce) && coverage < 1.0f)
			ApplyIce(material, normal, position, length(relativePosition), 1.0f - coverage);
		[branch] if (coverage > 0.0f)
		{
			NativeSnowSurface snow;
			if (NativeEvaluateSnowSurface(coverage, position, normal, footprint, true, snow)) {
				normal = normalize(lerp(normal, snow.normal, coverage));
				material.BaseColor = lerp(material.BaseColor, ReflectanceToWorking(snow.diffuseReflectance), painted * (1.0f - weather));
				material.Roughness = lerp(material.Roughness, snow.roughness, coverage);
				material.F0 = lerp(material.F0, snow.dielectricF0, coverage);
			}
		}
	}
}
#endif
