#pragma once

#include "Deferred.h"
#include "Features/CloudShadows.h"
#include "Features/PhysicalSky.h"
#include "Features/TerrainShadows.h"
#include "Features/VolumetricShadows.h"
#include "Globals.h"
#include "Utils/ActiveClusteredLighting.h"

namespace ScreenSpacePhysicalParticles
{
	/** @brief Binds the shared directional, terrain, cloud shadow and Physical Sky sun transmittance inputs for a forward particle draw. */
	inline void BindSceneShadowResources(ID3D11DeviceContext* a_context)
	{
		ClusteredLighting::BindTracedVisibilityPixel(a_context);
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
