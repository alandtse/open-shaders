#pragma once

#include "Utils/MathUtils.h"
#include "../../../package/Shaders/Common/IlluminationHit.hlsli"
#include "../../../package/Shaders/Common/NativeReceiverGrid.hlsli"

#include <nlohmann/json.hpp>

namespace DX12
{
	/** @brief Live FidelityFX overrides. A negative value selects the provider default. */
	struct RegenerationSettings
	{
		static constexpr float kDefault = -1.f;
		static constexpr Util::Range kNormal{ 0.f, 256.f }, kStability{ 0.f, 1.f }, kRadiance{ 0.01f, 65504.f };
		static constexpr Util::Range kClip{ 0.f, 10.f }, kRelaxation{ 0.f, 1.f }, kDisocclusion{ 0.f, 1.f };
		float normalStrength = kDefault, stabilityBias = kDefault, maxRadiance = kDefault;
		float radianceClip = kDefault, kernelRelaxation = kDefault, disocclusionThreshold = kDefault;
		bool operator==(const RegenerationSettings&) const = default;
	};

	NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_ONLY_SERIALIZE(RegenerationSettings,
		normalStrength, stabilityBias, maxRadiance, radianceClip, kernelRelaxation, disocclusionThreshold)

	inline void from_json(const nlohmann::json& input, RegenerationSettings& values)
	{
		values = {};
		const auto read = [&](const char* key, float& value, Util::Range range) {
			if (const auto it = input.find(key); it != input.end() && it->is_number() && *it >= 0)
				value = Util::ClampFinite(it->get<float>(), range.minimum, range.maximum, values.kDefault);
		};
		read("normalStrength", values.normalStrength, values.kNormal);
		read("stabilityBias", values.stabilityBias, values.kStability);
		read("maxRadiance", values.maxRadiance, values.kRadiance);
		read("radianceClip", values.radianceClip, values.kClip);
		read("kernelRelaxation", values.kernelRelaxation, values.kRelaxation);
		read("disocclusionThreshold", values.disocclusionThreshold, values.kDisocclusion);
	}

	/** @brief Independent sampling and reconstruction choices for a lighting signal. */
	struct IlluminationTrace
	{
		bool checkerboard = false;
		bool rayRegeneration = false;
		bool quarter = true;
		RegenerationSettings fsr;
		bool operator==(const IlluminationTrace&) const = default;
	};

	NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_ONLY_SERIALIZE(IlluminationTrace, checkerboard, rayRegeneration, quarter, fsr)

	inline void from_json(const nlohmann::json& input, IlluminationTrace& values)
	{
		const auto enabled = [&](const char* key, bool fallback = false) {
			const auto entry = input.find(key);
			return entry != input.end() && entry->is_boolean() ? entry->get<bool>() : fallback;
		};
		values = { enabled("checkerboard"), enabled("rayRegeneration"), enabled("quarter", values.quarter) };
		if (input.is_object())
			values.fsr = input.value("fsr", RegenerationSettings{});
	}

	enum class AmbientOcclusion : uint32_t
	{
		Off,
		ScreenSpace,
		RayTraced
	};

	/** @brief Live secondary ray settings for the raster renderer. */
	struct IlluminationSettings
	{
		static constexpr Util::Range kStrength{ 0.0f, 3.0f };
		static constexpr Util::Range kDistance{ 128.0f, 32768.0f };
		static constexpr Util::Range kRoughness{ 0.0f, 1.0f };
		static constexpr Util::Range kAORadius{ 4.0f, kDistance.minimum };
		static constexpr Util::Range kAOStrength{ 0.0f, 1.0f };
		static constexpr Util::Range kEmitterRadius{ 0.f, 64.f };
		static constexpr Util::Range kAngularRadius{ 0.f, 5.f };
		static constexpr float kReflectionStep = 0.01f;
		static constexpr float kDefaultDistance = 8192.0f;

		bool enableGI = true;
		bool enableReflections = true;
		bool waterReflections = true;
		bool offscreenGI = true;
		bool offscreenReflections = true;
		bool secondaryShadows = true;
		float giStrength = 1.0f;
		float reflectionStrength = 1.0f;
		float giDistance = kDefaultDistance;
		float reflectionDistance = kDefaultDistance;
		float maxRoughness = kRoughness.maximum;
		AmbientOcclusion occlusion = AmbientOcclusion::Off;
		float aoRadius = 64.0f;
		float aoStrength = 0.75f;
		float waterReflectionStrength = 0.35f;
		float reflectionGlossiness = 0.50f;
		bool stochasticShadows = false;
		bool dominantLight = true;
		float emitterRadius = 4.f;
		float angularRadius = 0.27f;
		IlluminationTrace giTrace, reflectionTrace, aoTrace;
		IlluminationTrace shadowTrace{ .quarter = false };
		bool operator==(const IlluminationSettings&) const = default;

		bool TraceGI() const { return enableGI && giStrength > 0; }
		bool TraceWater() const { return enableReflections && waterReflections && waterReflectionStrength > 0; }
		bool TraceAO() const { return occlusion == AmbientOcclusion::RayTraced && aoStrength > 0; }

		/** @brief Keep the shared trace constants within one 256-byte CBV. */
		uint32_t OcclusionFlags() const
		{
			using namespace DX12Native;
			if (occlusion == AmbientOcclusion::Off || aoStrength <= 0)
				return 0;
			static_assert(kAORadius.maximum <= kHitAOQuantization);
			return (TraceAO() ? kHitRayAO : kHitScreenAO) |
			       (uint32_t(aoRadius + 0.5f) << kHitAORadiusShift) |
			       (uint32_t(aoStrength * kHitAOQuantization + 0.5f) << kHitAOStrengthShift);
		}
	};

	NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_ONLY_SERIALIZE(
		IlluminationSettings, enableGI, enableReflections, waterReflections, offscreenGI, offscreenReflections,
		secondaryShadows, giStrength, reflectionStrength, giDistance, reflectionDistance, maxRoughness, giTrace, reflectionTrace,
		occlusion, aoRadius, aoStrength, waterReflectionStrength, reflectionGlossiness, stochasticShadows, dominantLight,
		emitterRadius, angularRadius, shadowTrace, aoTrace)

	/** @brief Load valid overrides individually, falling back to defaults for missing or malformed values. */
	inline void from_json(const nlohmann::json& input, IlluminationSettings& values)
	{
		values = {};
		if (!input.is_object())
			return;
		if (const auto it = input.find("shadowTrace"); it != input.end())
			from_json(*it, values.shadowTrace);
		values.aoTrace = input.value("aoTrace", IlluminationTrace{});
		values.giTrace = input.value("giTrace", IlluminationTrace{});
		values.reflectionTrace = input.value("reflectionTrace", IlluminationTrace{});
		const auto toggle = [&](const char* key, bool& value) {
			if (const auto it = input.find(key); it != input.end() && it->is_boolean())
				value = it->get<bool>();
		};
		const auto slider = [&](const char* key, float& value, Util::Range range) {
			if (const auto it = input.find(key); it != input.end() && it->is_number())
				value = Util::ClampFinite(it->get<float>(), range.minimum, range.maximum, value);
		};
		toggle("stochasticShadows", values.stochasticShadows);
		toggle("dominantLight", values.dominantLight);
		slider("emitterRadius", values.emitterRadius, values.kEmitterRadius);
		slider("angularRadius", values.angularRadius, values.kAngularRadius);
		slider("waterReflectionStrength", values.waterReflectionStrength, values.kRoughness);
		slider("reflectionGlossiness", values.reflectionGlossiness, values.kRoughness);
		values.waterReflectionStrength = Util::QuantizeFloat(values.waterReflectionStrength, values.kReflectionStep);
		toggle("enableGI", values.enableGI);
		toggle("enableReflections", values.enableReflections);
		toggle("waterReflections", values.waterReflections);
		toggle("offscreenGI", values.offscreenGI);
		toggle("offscreenReflections", values.offscreenReflections);
		toggle("secondaryShadows", values.secondaryShadows);
		slider("giStrength", values.giStrength, values.kStrength);
		slider("reflectionStrength", values.reflectionStrength, values.kStrength);
		slider("giDistance", values.giDistance, values.kDistance);
		slider("reflectionDistance", values.reflectionDistance, values.kDistance);
		slider("maxRoughness", values.maxRoughness, values.kRoughness);
		if (const auto mode = input.find("occlusion"); mode != input.end() && mode->is_number_integer() &&
			*mode >= 0 && *mode <= uint32_t(AmbientOcclusion::RayTraced))
			values.occlusion = mode->get<AmbientOcclusion>();
		slider("aoRadius", values.aoRadius, values.kAORadius);
		slider("aoStrength", values.aoStrength, values.kAOStrength);
	}

	/** @brief Choose signals and reconstruction for one DXR dispatch. */
	struct IlluminationPlan
	{
		uint32_t active = 0, checker = 0, regeneration = 0, denoise = 0, quarter = 0;
		uint32_t scale = DX12Native::kIlluminationScale;

		explicit IlluminationPlan(const IlluminationSettings& settings)
		{
			using namespace DX12Native;
			const auto add = [&](uint32_t signal, const IlluminationTrace& options) {
				active |= signal;
				if (options.quarter)
					quarter |= signal;
				else
					scale = 1;
				if (options.checkerboard)
					checker |= signal;
				if (options.rayRegeneration)
					regeneration |= signal;
				denoise |= signal;
			};
			if (settings.TraceGI())
				add(kHitGI, settings.giTrace);
			if (settings.TraceAO())
				add(kHitAO, settings.aoTrace);
			if (settings.enableReflections && (settings.reflectionStrength > 0 || settings.TraceWater()))
				add(kHitReflection, settings.reflectionTrace);
		}

		/** @brief GI and AO occupy separate channels of a common history. */
		uint32_t DenoiseOutputs(uint32_t regenerated) const
		{
			using namespace DX12Native;
			const auto native = denoise & ~regenerated;
			return (native & kHitReflection) | ((native & (kHitGI | kHitAO)) ? kHitGI : 0u);
		}
	};
}
