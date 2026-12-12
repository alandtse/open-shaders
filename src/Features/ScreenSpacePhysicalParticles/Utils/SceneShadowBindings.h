#pragma once

#include "Deferred.h"
#include "Features/CloudShadows.h"
#include "Features/PhysicalSky.h"
#include "Features/TerrainShadows.h"
#include "Features/VolumetricShadows.h"
#include "Globals.h"

namespace ScreenSpacePhysicalParticles
{
	inline constexpr UINT kShadowTransformsSlot = 98;
	inline constexpr UINT kTerrainShadowsSlot = 60;
	inline constexpr UINT kCloudShadowsSlot = 25;

	/** @brief Binds the shared directional, terrain, cloud shadow and Physical Sky sun transmittance inputs for a forward particle draw. */
	inline void BindSceneShadowResources(ID3D11DeviceContext* a_context)
	{
		if (globals::features::volumetricShadows.loaded) {
			// Particle draws run in an isolated context state, so VolumetricShadows' bind cache must not be used here.
			ID3D11ShaderResourceView* shadowMap = globals::features::volumetricShadows.shadowCopySRV;
			a_context->PSSetShaderResources(VolumetricShadows::kSharedShadowMapShaderSlot, 1, &shadowMap);
			auto* lights = globals::deferred->directionalShadowLights;
			ID3D11ShaderResourceView* transforms = lights ? lights->srv.get() : nullptr;
			a_context->PSSetShaderResources(kShadowTransformsSlot, 1, &transforms);
		}
		if (globals::features::terrainShadows.loaded) {
			auto& texture = globals::features::terrainShadows.texShadowHeight;
			ID3D11ShaderResourceView* terrain = texture ? texture->srv.get() : nullptr;
			a_context->PSSetShaderResources(kTerrainShadowsSlot, 1, &terrain);
		}
		if (globals::features::cloudShadows.loaded) {
			auto* texture = globals::features::cloudShadows.texCubemapCloudOccCopy;
			ID3D11ShaderResourceView* clouds = texture ? texture->srv.get() : nullptr;
			a_context->PSSetShaderResources(kCloudShadowsSlot, 1, &clouds);
		}
		if (globals::features::physicalSky.loaded) {
			globals::features::physicalSky.BindShadowResources(a_context);
		}
	}
}
