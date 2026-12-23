#pragma once

#include "Feature.h"
#include "Utils/ParticleLightPipeline.h"
#include "Utils/PlacedLightIntensity.h"

namespace NativeLLF
{
	/** @brief Owns native light delivery and replaces the baseline Light Limit Fix. */
	class LightingFeature final
	{
	public:
		/** @brief Loads native lighting settings. */
		void LoadSettings(json& input);
		/** @brief Saves native lighting settings. */
		static void SaveSettings(json& output, const LightingFeature* instance);

		/** @brief Installs engine hooks after loading. */
		void PostPostLoad();
		/** @brief Initializes resources after game data loads. */
		void DataLoaded();
		/** @brief Sets up native lighting render resources. */
		void SetupResources();
		/** @brief Runs native lighting preparation before shadow maps. */
		void PreShadowMaps();
		/** @brief Runs the native lighting frame prepass. */
		void Prepass();
		/** @brief Resets native lighting state. */
		void Reset();
		/** @brief Resets scene state at a loading transition. */
		void OnSceneTransitionReset(bool opening);

	private:
		void ApplySettings();
		void EnforceFixedSettings();

		ParticleLighting::Settings particleSettings;
		Util::PlacedLightSettings placedSettings;
	};
}
