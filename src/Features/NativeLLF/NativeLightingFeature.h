#pragma once

#include "Feature.h"
#include "Utils/ParticleLightPipeline.h"
#include "Utils/PlacedLightIntensity.h"

namespace NativeLLF
{
	/** @brief Exclusive native replacement for baseline Light Limit Fix. */
	class LightingFeature final : public Feature
	{
	public:
		std::string GetName() override { return "Native LLF"; }
		std::string GetDisplayName() override { return T("feature.native_llf.name", "Native LLF"); }
		std::string GetShortName() override { return "NativeLLF"; }
		std::string_view GetCategory() const override { return FeatureCategories::kLighting; }
		std::string_view GetShaderDefineName() override { return "LIGHT_LIMIT_FIX"; }
		std::vector<std::pair<std::string_view, std::string_view>> GetShaderDefineOptions() override;
		bool HasShaderDefine(RE::BSShader::Type) override { return true; }
		bool IsCore() const override { return true; }
		bool IsAlwaysEnabled() const override { return true; }
		bool IsInMenu() const override { return false; }
		bool IsInFeatureList() const override { return false; }
		bool SupportsVR() override { return false; }
		void DrawSettings() override {}
		void RegisterUxActions() override;
		void LoadSettings(json& input) override;
		void SaveSettings(json& output) override;
		void RestoreDefaultSettings() override;

		void PostPostLoad() override;
		void DataLoaded() override;
		void SetupResources() override;
		bool WantsPreShadowMapsHook() const override;
		void PreShadowMaps() override;
		void Prepass() override;
		void Reset() override;
		void OnSceneTransitionReset(bool opening) override;

		/** @brief Carry existing controls forward when the native settings section is absent. */
		void ImportLegacySettings(const ParticleLighting::Settings& particles, const Util::PlacedLightSettings& placed, bool directionalHair);

	private:
		void ApplySettings();
		void EnforceFixedSettings();

		ParticleLighting::Settings particleSettings;
		Util::PlacedLightSettings placedSettings;
		bool hasNativeSettings = false;
	};
}
