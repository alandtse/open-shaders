#ifndef __SCENE_AMBIENT_HLSLI__
#define __SCENE_AMBIENT_HLSLI__

namespace SceneAmbient
{
	/** @brief Applies the world diffuse IBL to a directional ambient colour; the includer must already have included the IBL and Skylighting headers when those features are defined. */
	float3 ApplyIBL(float3 directionalAmbientColor, float3 ambientNormal, float skylightingDiffuse, float3 positionWS, bool inWorld, bool inReflection)
	{
#if defined(IBL)
		if (ImageBasedLighting::UseForDraw()) {
			if (!(SharedData::iblSettings.UseStaticIBL && !inWorld && !inReflection)) {
#	if defined(SKYLIGHTING) && !defined(INTERIOR)
				directionalAmbientColor = ImageBasedLighting::GetDiffuseIBLOccluded(directionalAmbientColor, -ambientNormal, skylightingDiffuse, positionWS);
#	else
				directionalAmbientColor = ImageBasedLighting::GetDiffuseIBL(directionalAmbientColor, -ambientNormal, positionWS);
#	endif
			}
		}
#endif
		return directionalAmbientColor;
	}

	/** @brief True unless world diffuse IBL replaces the skylighting ambient term (IBL enabled outside interiors). */
	bool SkylightingAppliesToAmbient()
	{
#if defined(IBL) && !defined(INTERIOR)
		return !ImageBasedLighting::UseForDraw();
#else
		return true;
#endif
	}
}

#endif
