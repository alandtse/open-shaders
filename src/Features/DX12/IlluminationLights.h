#pragma once

#include "../LightLimitFix/RadiusMath.h"
#include "../NativeLLF/NativeLLF.h"
#include "DirectLightingPolicy.h"
#include "NativeWorldClusterPolicy.h"
#include "Utils/PointLightFlags.h"

namespace DX12Native
{
	/** @brief Packs one lamp for shading at ray hits. A rejected lamp stays empty so that cluster indices remain valid. */
	inline HitLight PackHitLight(const NativeLLF::Source& source, const ClusteredLighting::NativeLightData& raster, float emissionGain)
	{
		using Flag = PointLightFlags::Flags;
		const auto& light = source.light;
		const auto& position = light.position;
		const auto& color = light.color;
		const WorldClusters::Sphere sphere{ { position.x, position.y, position.z }, light.radius };
		if (raster.lightFlags.any(Flag::Disabled) || !WorldClusters::Valid(sphere) || !std::isfinite(light.fade) || light.fade <= 0 ||
			!std::isfinite(color.x) || !std::isfinite(color.y) || !std::isfinite(color.z))
			return {};
		const float fade = light.fade * emissionGain;
		const bool particle = raster.lightFlags.any(Flag::Particle);
		const bool inverse = !particle && raster.lightFlags.any(Flag::InverseSquare);
		constexpr float kParticleExponent = 4.0f;
		return { { position.x, position.y, position.z, light.radius },
			{ std::max(color.x, 0.f) * fade, std::max(color.y, 0.f) * fade, std::max(color.z, 0.f) * fade, 0.f },
			light.nativeSpot, { raster.fadeZone, raster.sizeBias, inverse ? ISLMath::ScaledUnitsSq : 0.f, particle ? kParticleExponent : std::max(light.falloffExponent, 1.f) } };
	}

	/** @brief Packs one lamp whose shadows are traced. */
	inline HitLight PackDirectLight(const NativeLLF::Source& source, const ClusteredLighting::NativeLightData& raster,
		const DX12::DirectLightingSettings& settings, float emissionGain)
	{
		return PackDirectLight(PackHitLight(source, raster, emissionGain),
			{ source.light.emitterRadius, source.light.referenceID, source.authoredShadowCaster, source.carried,
				!source.spot || source.projectionValid },
			settings);
	}
}
