#ifndef __EFFECT_CONTRAST_DEPENDENCY_HLSL__
#define __EFFECT_CONTRAST_DEPENDENCY_HLSL__

#include "Common/Color.hlsli"
#include "Common/Math.hlsli"
#include "Common/SharedData.hlsli"

#if !defined(VSHADER)
/// Keeps glowing effects as strong against physical sunlight as they were authored against the game's.
namespace EffectContrast
{
	bool UsesPhysicalSky()
	{
#	if defined(PHYSICAL_SKY)
		return SharedData::physSkyData.enabled && ENABLE_LL && SharedData::linearLightingSettings.isDirLightLinear &&
		       !SharedData::InInterior && !SharedData::InMapMenu;
#	else
		return false;
#	endif
	}

	/// Factor for an authored color while UsesPhysicalSky() holds.
	float PhysicalSkyScale()
	{
		// Authored white sunlight receives the Lambert factor and image-space scale that the physical override bypasses.
		const float authoredSunlight = Math::PI * max(1.0, SharedData::linearLightingSettings.dirLightMult);
		const float physicalSunlight = Color::RGBToLuminance(SharedData::DirLightColor.rgb, Color::kRec709LuminanceWeights);
		return Color::LinearToSkyrimGamma(max(1.0, physicalSunlight / authoredSunlight));
	}
}
#endif

#endif
