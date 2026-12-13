#pragma once

#include <optional>

#include "Feature.h"

/**
 * @brief Core feature enabling Lighting shader support for Light Bleed Fix.
 *
 * Light Bleed Fix (an SKSE plugin) keeps point lights from shining through walls: it renders a
 * depth cubemap for each light it handles and binds the cubemaps, with a table of those lights,
 * to the Lighting pixel shader at t32 and t33. The LIGHT_BLEED_FIX define in Lighting.hlsl
 * multiplies each Light Limit Fix point light's shadow by the plugin's visibility for it.
 *
 * This feature enables that define while the plugin is installed. It self-disables in
 * PostPostLoad when the plugin is absent, so the Lighting shaders keep their exact form and
 * nothing reads the two slots - and because that runs before shader cache validation, regular
 * feature validation recompiles the Lighting shaders whenever the plugin is installed or removed.
 */
struct LightBleedFix : Feature
{
	virtual inline std::string GetName() override { return "Light Bleed Fix"; }
	virtual std::string GetDisplayName() override { return T("feature.light_bleed_fix.name", "Light Bleed Fix"); }
	virtual inline std::string GetShortName() override { return "LightBleedFix"; }
	virtual inline std::string_view GetShaderDefineName() override { return "LIGHT_BLEED_FIX"; }
	virtual inline bool HasShaderDefine(RE::BSShader::Type t) override { return t == RE::BSShader::Type::Lighting; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kLighting; }
	virtual inline bool SupportsVR() override { return true; }
	/** @brief Explains a missing companion plugin after the SKSE plugin probe completes. */
	const char* GetUnavailableMessage() const override;

	/** @brief The subtitle under the feature's name in the settings header; no key features. */
	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.light_bleed_fix.description", "{brand} integration feature for Light Bleed Fix"), {} };
	}

	/** @brief Disables the feature when the Light Bleed Fix plugin is not installed. */
	virtual void PostPostLoad() override;

	virtual bool IsCore() const override { return true; }

private:
	/** @brief Companion plugin presence, probed once in PostPostLoad; the module list doesn't change after SKSE plugin load. */
	std::optional<bool> companionPluginDetected;
};
