#pragma once

#include "Deferred.h"
#include "Features/CloudShadows.h"
#include "Features/ExponentialHeightFog.h"
#include "Features/IBL.h"
#include "Features/PhysicalSky.h"
#include "Features/TerrainShadows.h"
#include "Features/VolumetricShadows.h"
#include "Globals.h"
#include "Utils/AsyncShaderSet.h"

namespace ScreenSpacePhysicalParticles
{
	/** @brief Adds the defines of the loaded features that change outdoor light or its large shadows. */
	inline void AppendSceneLightDefines(Util::AsyncShaderSet::Defines& a_defines)
	{
		if (globals::features::ibl.loaded)
			a_defines.emplace_back("IBL", "");
		if (globals::features::exponentialHeightFog.loaded)
			a_defines.emplace_back("EXP_HEIGHT_FOG", "");
		if (globals::features::physicalSky.loaded)
			a_defines.emplace_back("PHYSICAL_SKY", "");
		if (globals::features::terrainShadows.loaded)
			a_defines.emplace_back("TERRAIN_SHADOWS", "");
		if (globals::features::cloudShadows.loaded)
			a_defines.emplace_back("CLOUD_SHADOWS", "");
	}

	/** @brief Binds the shared directional, terrain, cloud shadow and Physical Sky sun transmittance inputs for a forward particle draw. */
	inline void BindSceneShadowResources(ID3D11DeviceContext* a_context)
	{
		if (globals::features::volumetricShadows.loaded) {
			// Particle draws run in an isolated context state, so VolumetricShadows' bind cache must not be used here.
			globals::features::volumetricShadows.BindShadowMap(a_context);
			globals::deferred->BindDirectionalShadowLights(a_context);
		}
		if (globals::features::terrainShadows.loaded) {
			globals::features::terrainShadows.BindShadowHeight(a_context);
		}
		if (globals::features::cloudShadows.loaded) {
			globals::features::cloudShadows.BindOcclusion();
		}
		if (globals::features::physicalSky.loaded) {
			globals::features::physicalSky.BindShadowResources(a_context);
		}
	}
}
