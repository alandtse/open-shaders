#pragma once

#include "ClusteredLightData.h"
#include "Game.h"

namespace Util
{
	inline constexpr float kJsonPlacedLightIntensityMin = 0.0f;
	inline constexpr float kJsonPlacedLightIntensityMax = 8.0f;

	struct PlacedLightSettings
	{
		float JsonPlacedLightIntensity = 1.0f;
		bool JsonPlacedLightsInteriorsOnly = false;
		bool JsonPlacedLightsPortalStrictOnly = false;
	};

	/** @brief Keep placement-specific controls within their supported range. */
	void SanitizePlacedLightSettings(PlacedLightSettings& settings);

	class PlacedLightIntensity
	{
	public:
		/** @brief Begin a frame's placed-emitter classification. */
		void Refresh();
		/** @brief Drop cached scene identities. */
		void Clear() { cache.clear(); }
		/** @brief Apply placement-specific intensity to the emitter record. */
		void Apply(ClusteredLighting::LightData& light, const PlacedLightSettings& settings,
			RE::BSLight* source, RE::NiLight* lightNode, bool portalStrict, bool interior);

	private:
		bool IsPlacedLight(RE::BSLight* source, RE::NiLight* light);
		eastl::hash_map<RE::NiLight*, bool> cache;
		FrameChecker frameChecker;
	};
}
