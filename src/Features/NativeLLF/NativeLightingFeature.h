#pragma once

#include "Feature.h"
#include "Utils/ParticleLightPipeline.h"
#include "Utils/PlacedLightIntensity.h"

namespace NativeLLF
{
	// Exclusive native replacement for baseline Light Limit Fix.
	class LightingFeature final
	{
	public:
		bool loaded = false;
		void LoadSettings(json& input);
		static void SaveSettings(json& output, const LightingFeature* instance);

		void PostPostLoad();
		void DataLoaded();
		void SetupResources();
		void PreShadowMaps();
		void Prepass();
		void Reset();
		void OnSceneTransitionReset(bool opening);

	private:
		void ApplySettings();
		void EnforceFixedSettings();

		ParticleLighting::Settings particleSettings;
		Util::PlacedLightSettings placedSettings;
	};
}
