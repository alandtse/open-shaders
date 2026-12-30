#pragma once

#include "../../../package/Shaders/Common/DirectLightingABI.hlsli"
#include "../../../package/Shaders/Common/IlluminationHit.hlsli"
#include "../../../package/Shaders/Common/NativeReceiverGrid.hlsli"
#include "AdaptiveWorkloadBudget.h"
#include "Utils/MathUtils.h"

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
		const auto read = [&](const char* key, float& value, Util::Range range) {
			if (const auto it = input.find(key); it != input.end() && it->is_number())
				value = *it < 0 ? values.kDefault : Util::ClampFinite(it->get<float>(), range.minimum, range.maximum, value);
		};
		read("normalStrength", values.normalStrength, values.kNormal);
		read("stabilityBias", values.stabilityBias, values.kStability);
		read("maxRadiance", values.maxRadiance, values.kRadiance);
		read("radianceClip", values.radianceClip, values.kClip);
		read("kernelRelaxation", values.kernelRelaxation, values.kRelaxation);
		read("disocclusionThreshold", values.disocclusionThreshold, values.kDisocclusion);
	}

	inline void ReadTraceToggle(const nlohmann::json& input, const char* key, bool& value)
	{
		if (const auto it = input.find(key); it != input.end() && it->is_boolean())
			value = it->get<bool>();
	}

	/** @brief Native sampling for shadows, ray-traced AO and reflections. */
	struct IlluminationSampling
	{
		bool checkerboard = false;
		bool quarter = true;
		bool operator==(const IlluminationSampling&) const = default;
	};

	NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_ONLY_SERIALIZE(IlluminationSampling, checkerboard, quarter)

	inline void from_json(const nlohmann::json& input, IlluminationSampling& values)
	{
		ReadTraceToggle(input, "checkerboard", values.checkerboard);
		ReadTraceToggle(input, "quarter", values.quarter);
	}

	/** @brief Only diffuse GI can select FSR Ray Regeneration. */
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
		ReadTraceToggle(input, "checkerboard", values.checkerboard);
		ReadTraceToggle(input, "rayRegeneration", values.rayRegeneration);
		ReadTraceToggle(input, "quarter", values.quarter);
		if (const auto it = input.find("fsr"); it != input.end() && it->is_object())
			from_json(*it, values.fsr);
	}

	/** @brief Edge-aware spatial reconstruction and bounded temporal accumulation per signal. */
	struct NativeFilterSettings
	{
		static constexpr Util::Range kSpatial{ 0.f, 2.f }, kTemporal{ 0.f, 1.f };
		static constexpr Util::Range kNormal{ 0.f, 0.999f }, kDepth{ 0.f, 0.1f }, kEdge{ 0.f, 1.f };
		static constexpr Util::IntegerRange kFrames{ 0, 8 };
		float spatialStrength = 1.f, historyWeight = 0.5f, normalAgreement = 0.9f, depthTolerance = 0.015f;
		uint32_t historyFrames = 1;
		float edgeStrength = 1.f;
		bool operator==(const NativeFilterSettings&) const = default;
	};

	NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_ONLY_SERIALIZE(NativeFilterSettings,
		spatialStrength, historyWeight, normalAgreement, depthTolerance, historyFrames, edgeStrength)

	enum class AmbientOcclusion : uint32_t
	{
		Off,
		ScreenSpace,
		RayTraced
	};

	/** @brief Traced lamp and sun visibility that replaces shadow maps in interiors. */
	struct DirectLightingSettings
	{
		static constexpr Util::Range kSamples{ 1.0f, float(DX12Native::kDirectMaxSamples) };
		static constexpr Util::Range kLampSize{ 0.0f, 32.0f };
		static constexpr Util::Range kSunSoftness{ 0.0f, 3.0f };
		static constexpr Util::Range kFixtureClearance{ 0.0f, 64.0f };
		static constexpr Util::Range kContactLength{ 1.0f, 24.0f };
		static constexpr Util::Range kMicroShadows{ 0.0f, 1.0f };
		static constexpr Util::Range kGlowStrength{ 0.0f, 4.0f };
		static constexpr Util::Range kAuthoredFill{ 0.0f, 1.0f };

		bool enabled = true;
		bool allLampsCastShadows = true;
		bool denoise = true;
		bool recurrent = false;
		bool sizeByReach = true;
		bool contactShadows = true;
		bool colouredShadows = true;
		bool glowLamps = true;
		float samples = 2.0f;
		float lampSize = 8.0f;
		float contactLength = 6.0f;
		float microShadows = 1.0f;
		float glowStrength = 1.0f;
		float sunSoftness = 0.5f;
		float fixtureClearance = 32.0f;
		float authoredFill = 0.0f;
		bool operator==(const DirectLightingSettings&) const = default;
	};

	NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_ONLY_SERIALIZE(
		DirectLightingSettings, enabled, allLampsCastShadows, denoise, recurrent, samples, lampSize, sunSoftness, fixtureClearance,
		sizeByReach, contactShadows, colouredShadows, glowLamps, contactLength, microShadows, glowStrength, authoredFill)

	/** @brief Loads valid overrides individually, falling back to defaults for missing or malformed values. */
	inline void from_json(const nlohmann::json& input, DirectLightingSettings& values)
	{
		values = {};
		if (!input.is_object())
			return;
		const auto toggle = [&](const char* key, bool& value) {
			if (const auto it = input.find(key); it != input.end() && it->is_boolean())
				value = it->get<bool>();
		};
		const auto slider = [&](const char* key, float& value, Util::Range range) {
			if (const auto it = input.find(key); it != input.end() && it->is_number())
				value = Util::ClampFinite(it->get<float>(), range.minimum, range.maximum, value);
		};
		toggle("enabled", values.enabled);
		toggle("allLampsCastShadows", values.allLampsCastShadows);
		toggle("denoise", values.denoise);
		toggle("recurrent", values.recurrent);
		toggle("sizeByReach", values.sizeByReach);
		toggle("contactShadows", values.contactShadows);
		toggle("colouredShadows", values.colouredShadows);
		toggle("glowLamps", values.glowLamps);
		slider("glowStrength", values.glowStrength, values.kGlowStrength);
		slider("contactLength", values.contactLength, values.kContactLength);
		slider("microShadows", values.microShadows, values.kMicroShadows);
		slider("samples", values.samples, values.kSamples);
		slider("lampSize", values.lampSize, values.kLampSize);
		slider("sunSoftness", values.sunSoftness, values.kSunSoftness);
		slider("authoredFill", values.authoredFill, values.kAuthoredFill);
		slider("fixtureClearance", values.fixtureClearance, values.kFixtureClearance);
	}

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
		static constexpr NativeFilterSettings kShadowNative{ .spatialStrength = 1.5f, .historyWeight = 0.15f, .depthTolerance = 0.006f };
		static constexpr NativeFilterSettings kGINative{ .historyFrames = 3 };
		static constexpr NativeFilterSettings kReflectionNative{ .historyWeight = 0.8f, .historyFrames = 8 };

		bool enableGI = true;
		bool enableReflections = true;
		bool waterReflections = true;
		bool offscreenGI = true;
		bool offscreenReflections = true;
		bool secondaryShadows = true;
		bool glossyReflectionsOnly = true;
		bool reflectionEdgeGlow = false;
		float giStrength = 1.20f;
		float reflectionStrength = 1.0f;
		float giDistance = kDefaultDistance;
		float reflectionDistance = kDefaultDistance;
		float maxRoughness = kRoughness.maximum;
		AmbientOcclusion occlusion = AmbientOcclusion::RayTraced;
		float aoRadius = 32.0f;
		float aoStrength = 1.0f;
		float waterReflectionStrength = 0.35f;
		float reflectionGlossiness = 0.50f;
		bool stochasticShadows = true;
		bool dominantLight = true;
		float emitterRadius = 1.f;
		float angularRadius = 0.27f;
		IlluminationTrace giTrace{ .rayRegeneration = true, .fsr = { .normalStrength = 16.f, .radianceClip = 4.f } };
		IlluminationSampling reflectionTrace, aoTrace, shadowTrace;
		bool recurrentGI = false, recurrentAO = false, recurrentReflections = false;
		NativeFilterSettings shadowNative = kShadowNative, giNative = kGINative, reflectionNative = kReflectionNative, aoNative;
		DirectLightingSettings direct;
		bool operator==(const IlluminationSettings&) const = default;

		bool TraceGI() const { return enableGI && giStrength > 0; }
		bool TraceWater() const { return enableReflections && waterReflections && waterReflectionStrength > 0; }
		bool TraceAO() const { return occlusion == AmbientOcclusion::RayTraced && aoStrength > 0; }

		/** @brief Raise the gloss threshold for weak opaque reflectors as frame time grows. */
		float MinimumReflectionGloss(double pressure) const
		{
			constexpr float kDisabled = -1.f;
			constexpr float kBaseGloss = 0.60f, kBudgetGloss = 0.72f;
			if (!enableReflections || reflectionStrength <= 0)
				return kDisabled;
			if (!glossyReflectionsOnly)
				return 0.f;
			const auto load = std::clamp(pressure / kMaximumWorkloadStage, 0.0, 1.0);
			return std::lerp(kBaseGloss, kBudgetGloss, static_cast<float>(load));
		}

		/** @brief Invalidate only the indirect histories whose sampling or lighting changed. */
		uint32_t HistoryResetMask(const IlluminationSettings& old) const
		{
			using namespace DX12Native;
			uint32_t mask = direct != old.direct ? kHitGI | kHitReflection : 0u;
			if (TraceGI() != old.TraceGI() || recurrentGI != old.recurrentGI || giTrace != old.giTrace || giNative != old.giNative || giStrength != old.giStrength ||
				giDistance != old.giDistance || offscreenGI != old.offscreenGI || secondaryShadows != old.secondaryShadows)
				mask |= kHitGI;
			if (occlusion != old.occlusion || recurrentAO != old.recurrentAO || aoTrace != old.aoTrace || aoNative != old.aoNative ||
				aoRadius != old.aoRadius || aoStrength != old.aoStrength)
				mask |= kHitAO;
			if (enableReflections != old.enableReflections || recurrentReflections != old.recurrentReflections || reflectionTrace != old.reflectionTrace ||
				glossyReflectionsOnly != old.glossyReflectionsOnly || reflectionEdgeGlow != old.reflectionEdgeGlow ||
				reflectionNative != old.reflectionNative || reflectionStrength != old.reflectionStrength ||
				reflectionDistance != old.reflectionDistance ||
				offscreenReflections != old.offscreenReflections || secondaryShadows != old.secondaryShadows ||
				maxRoughness != old.maxRoughness || reflectionGlossiness != old.reflectionGlossiness ||
				waterReflections != old.waterReflections || waterReflectionStrength != old.waterReflectionStrength)
				mask |= kHitReflection;
			return mask;
		}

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
		secondaryShadows, glossyReflectionsOnly, reflectionEdgeGlow, giStrength, reflectionStrength, giDistance, reflectionDistance,
		maxRoughness, giTrace, reflectionTrace, recurrentGI, recurrentAO, recurrentReflections,
		occlusion, aoRadius, aoStrength, waterReflectionStrength, reflectionGlossiness, stochasticShadows, dominantLight,
		emitterRadius, angularRadius, shadowTrace, aoTrace, shadowNative, giNative, reflectionNative, aoNative, direct)

	/** @brief Load valid overrides individually, falling back to defaults for missing or malformed values. */
	inline void from_json(const nlohmann::json& input, IlluminationSettings& values)
	{
		values = {};
		if (!input.is_object())
			return;
		values.direct = input.value("direct", DirectLightingSettings{});
		const auto trace = [&](const char* key, auto& value) {
			if (const auto it = input.find(key); it != input.end() && it->is_object())
				from_json(*it, value);
		};
		trace("shadowTrace", values.shadowTrace);
		trace("aoTrace", values.aoTrace);
		trace("giTrace", values.giTrace);
		trace("reflectionTrace", values.reflectionTrace);
		const auto readFloat = [](const nlohmann::json& object, const char* key, float& value, Util::Range range) {
			if (const auto it = object.find(key); it != object.end() && it->is_number())
				value = Util::ClampFinite(it->get<float>(), range.minimum, range.maximum, value);
		};
		const auto native = [&](const char* key, NativeFilterSettings& filter) {
			const auto it = input.find(key);
			if (it == input.end() || !it->is_object())
				return;
			readFloat(*it, "spatialStrength", filter.spatialStrength, filter.kSpatial);
			readFloat(*it, "historyWeight", filter.historyWeight, filter.kTemporal);
			readFloat(*it, "normalAgreement", filter.normalAgreement, filter.kNormal);
			readFloat(*it, "depthTolerance", filter.depthTolerance, filter.kDepth);
			readFloat(*it, "edgeStrength", filter.edgeStrength, filter.kEdge);
			if (const auto frames = it->find("historyFrames"); frames != it->end() && frames->is_number_integer())
				filter.historyFrames = static_cast<uint32_t>(std::clamp<double>(frames->get<double>(), filter.kFrames.minimum, filter.kFrames.maximum));
		};
		native("shadowNative", values.shadowNative);
		native("giNative", values.giNative);
		native("aoNative", values.aoNative);
		native("reflectionNative", values.reflectionNative);
		const auto slider = [&](const char* key, float& value, Util::Range range) {
			readFloat(input, key, value, range);
		};
		ReadTraceToggle(input, "recurrentGI", values.recurrentGI);
		ReadTraceToggle(input, "recurrentAO", values.recurrentAO);
		ReadTraceToggle(input, "recurrentReflections", values.recurrentReflections);
		ReadTraceToggle(input, "stochasticShadows", values.stochasticShadows);
		ReadTraceToggle(input, "dominantLight", values.dominantLight);
		slider("emitterRadius", values.emitterRadius, values.kEmitterRadius);
		slider("angularRadius", values.angularRadius, values.kAngularRadius);
		slider("waterReflectionStrength", values.waterReflectionStrength, values.kRoughness);
		slider("reflectionGlossiness", values.reflectionGlossiness, values.kRoughness);
		values.waterReflectionStrength = Util::QuantizeFloat(values.waterReflectionStrength, values.kReflectionStep);
		ReadTraceToggle(input, "enableGI", values.enableGI);
		ReadTraceToggle(input, "enableReflections", values.enableReflections);
		ReadTraceToggle(input, "glossyReflectionsOnly", values.glossyReflectionsOnly);
		ReadTraceToggle(input, "reflectionEdgeGlow", values.reflectionEdgeGlow);
		ReadTraceToggle(input, "waterReflections", values.waterReflections);
		ReadTraceToggle(input, "offscreenGI", values.offscreenGI);
		ReadTraceToggle(input, "offscreenReflections", values.offscreenReflections);
		ReadTraceToggle(input, "secondaryShadows", values.secondaryShadows);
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
		uint32_t active = 0, checker = 0, regeneration = 0, recurrent = 0, quarter = 0;

		explicit IlluminationPlan(const IlluminationSettings& settings)
		{
			using namespace DX12Native;
			const auto add = [&](uint32_t signal, const auto& options, bool reuse) {
				active |= signal;
				if (reuse)
					recurrent |= signal;
				if (options.quarter)
					quarter |= signal;
				if (options.checkerboard)
					checker |= signal;
			};
			if (settings.TraceGI()) {
				add(kHitGI, settings.giTrace, settings.recurrentGI);
				if (settings.giTrace.rayRegeneration && !settings.recurrentGI)
					regeneration = kHitGI;
			}
			if (settings.TraceAO())
				add(kHitAO, settings.aoTrace, settings.recurrentAO);
			if (settings.enableReflections && (settings.reflectionStrength > 0 || settings.TraceWater()))
				add(kHitReflection, settings.reflectionTrace, settings.recurrentReflections);
		}

		/** @brief Outputs left for the native filter. GI and AO occupy separate channels of a common history. */
		uint32_t DenoiseOutputs(uint32_t finished) const
		{
			using namespace DX12Native;
			const auto native = active & ~((regeneration | recurrent) & finished);
			return (native & kHitReflection) | ((native & (kHitGI | kHitAO)) ? kHitGI : 0u);
		}
	};
}
