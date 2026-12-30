#pragma once

#include <algorithm>
#include <array>
#include <string_view>

namespace Util
{
	/** @brief A "Feature::Name" GPU pass or resource name, split at its first "::". */
	struct FeatureScopedName
	{
		std::string_view feature;  ///< Short name of the owning feature, or the prefix itself when no feature owns it
		std::string_view label;    ///< The rest of the name; the whole name when it has no "::"
	};

	namespace FeatureNamesDetail
	{
		struct Alias
		{
			std::string_view prefix;
			std::string_view feature;
		};

		/// Prefixes that differ from the short name of the feature that owns them.
		inline constexpr std::array kAliases = {
			Alias{ "ColorGrading", "PostProcessing" },
			Alias{ "Composite", "PostProcessing" },
			Alias{ "DX12NativeScene", "DX12" },
			Alias{ "DX12Resources", "DX12" },
			Alias{ "DX12SwapChain", "Upscaling" },
			Alias{ "DoF", "PostProcessing" },
			Alias{ "ENBAdaptation", "Effects11" },
			Alias{ "ENBDepthOfField", "Effects11" },
			Alias{ "ENBEffectPostPass", "Effects11" },
			Alias{ "EffectManager", "Effects11" },
			Alias{ "FidelityFX", "Upscaling" },
			Alias{ "FoveatedRender", "Upscaling" },
			Alias{ "HDR", "HDRDisplay" },
			Alias{ "IBL", "ImageBasedLighting" },
			Alias{ "LLF", "LightLimitFix" },
			Alias{ "NativeLLF", "DX12" },
			Alias{ "NeuralRendering", "Upscaling" },
			Alias{ "OSUtility", "CSUtility" },
			Alias{ "PerfMode", "Upscaling" },
			Alias{ "PhysicalLens", "PostProcessing" },
			Alias{ "RuntimeUpscaler", "Upscaling" },
			Alias{ "SCM", "LightLimitFix" },
			Alias{ "SSGI", "ScreenSpaceGI" },
			Alias{ "SSPP", "ScreenSpacePhysicalParticles" },
			Alias{ "SSS", "ScreenSpaceShadows" },
			Alias{ "StereoBlend", "VR" },
			Alias{ "StereoOpt", "VR" },
			Alias{ "Streamline", "Upscaling" },
			Alias{ "TextureManager", "Effects11" },
			Alias{ "UnderwaterDepthOfField", "CSUtility" },
			Alias{ "VRStereoOpt", "VR" },
		};
	}

	/** @brief Short name of the feature a name prefix stands for, or the prefix itself when no feature owns it. */
	constexpr std::string_view OwningFeature(std::string_view a_prefix)
	{
		const auto alias = std::ranges::find(FeatureNamesDetail::kAliases, a_prefix, &FeatureNamesDetail::Alias::prefix);
		return alias == FeatureNamesDetail::kAliases.end() ? a_prefix : alias->feature;
	}

	/** @brief Splits a pass or resource name into its owning feature and the rest; the feature is empty without a "::". */
	constexpr FeatureScopedName ParseFeatureName(std::string_view a_name)
	{
		constexpr std::string_view kSeparator = "::";
		const auto position = a_name.find(kSeparator);
		if (position == std::string_view::npos)
			return { {}, a_name };
		return { OwningFeature(a_name.substr(0, position)), a_name.substr(position + kSeparator.size()) };
	}

	/** @brief Whether a pass or resource name belongs to a feature; an empty feature matches every name. */
	constexpr bool IsFeatureName(std::string_view a_name, std::string_view a_feature)
	{
		return a_feature.empty() || ParseFeatureName(a_name).feature == a_feature;
	}
}
