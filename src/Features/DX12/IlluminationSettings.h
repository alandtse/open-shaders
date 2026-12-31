#pragma once

#include "../../../package/Shaders/Common/DirectLightingABI.hlsli"
#include "../../../package/Shaders/Common/IlluminationHit.hlsli"
#include "../../../package/Shaders/Common/NativeGeometryMasks.hlsli"
#include "../../../package/Shaders/Common/NativeReceiverGrid.hlsli"
#include "../../../package/Shaders/Common/RaytracedIllumination.hlsli"
#include "AdaptiveWorkloadBudget.h"
#include "Utils/MathUtils.h"

#include <cmath>
#include <nlohmann/json.hpp>

namespace DX12
{
	/** @brief A filter choice leaves ray eligibility and sampling density unchanged. */
	enum class ReconstructionMode : uint32_t
	{
		Off,
		Performance,
		Native
	};

	inline void ReadReconstructionMode(const nlohmann::json& input, const char* key, ReconstructionMode& value)
	{
		const auto it = input.find(key);
		if (it != input.end() && it->is_number_integer() && *it >= 0 && *it <= uint32_t(ReconstructionMode::Native))
			value = it->get<ReconstructionMode>();
	}

	inline void ReadTraceToggle(const nlohmann::json& input, const char* key, bool& value)
	{
		if (const auto it = input.find(key); it != input.end() && it->is_boolean())
			value = it->get<bool>();
	}

	/** @brief Sampling pattern on the shared illumination grid. */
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

	/** @brief Edge-aware spatial reconstruction and bounded temporal accumulation per signal. */
	struct NativeFilterSettings
	{
		static constexpr Util::Range kSpatial{ 0.f, 2.f }, kTemporal{ 0.f, 1.f };
		static constexpr Util::Range kNormal{ 0.f, 0.999f }, kDepth{ 0.f, 0.1f }, kEdge{ 0.f, 1.f };
		static constexpr Util::IntegerRange kFrames{ 0, 32 };
		static constexpr uint32_t kReflectionFrames = 16;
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

	/** @brief Preserve existing overrides when a preset specifies only some filter controls. */
	inline void ReadReconstructionFilter(const nlohmann::json& input, const char* key, NativeFilterSettings& filter, uint32_t maxFrames)
	{
		const auto object = input.find(key);
		if (object == input.end() || !object->is_object())
			return;
		const auto read = [&](const char* name, float& value, Util::Range range) {
			if (const auto it = object->find(name); it != object->end() && it->is_number())
				value = Util::ClampFinite(it->get<float>(), range.minimum, range.maximum, value);
		};
		read("spatialStrength", filter.spatialStrength, filter.kSpatial);
		read("historyWeight", filter.historyWeight, filter.kTemporal);
		read("normalAgreement", filter.normalAgreement, filter.kNormal);
		read("depthTolerance", filter.depthTolerance, filter.kDepth);
		read("edgeStrength", filter.edgeStrength, filter.kEdge);
		if (const auto frames = object->find("historyFrames"); frames != object->end() && frames->is_number_integer())
			filter.historyFrames = static_cast<uint32_t>(std::clamp<double>(frames->get<double>(), filter.kFrames.minimum, maxFrames));
	}

	/** @brief Shared lamp and sun visibility for Raytraced Illumination. */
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
		bool shadows = true;
		bool dominantLight = true;
		bool stochastic = true;
		static constexpr NativeFilterSettings kFilter{ .historyWeight = 0.75f, .normalAgreement = 0.5f, .depthTolerance = 0.02f, .historyFrames = 16 };
		ReconstructionMode mode = ReconstructionMode::Native;
		NativeFilterSettings filter = kFilter;
		bool sizeByReach = true;
		bool characterReceivers = true;
		bool characterCasters = true;
		bool contactShadows = true;
		bool colouredShadows = true;
		bool glowLamps = true;
		float samples = 1.0f;
		float lampSize = 2.0f;
		float contactLength = 6.0f;
		float microShadows = 1.0f;
		float glowStrength = 1.0f;
		float sunSoftness = 0.5f;
		float fixtureClearance = 32.0f;
		float authoredFill = 0.0f;
		bool operator==(const DirectLightingSettings&) const = default;

		[[nodiscard]] constexpr uint32_t CharacterMask() const
		{
			return (characterReceivers ? DX12Native::kDynamicReceiver : 0u) |
			       (characterCasters ? DX12Native::kDynamicCaster : 0u);
		}
	};

	NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_ONLY_SERIALIZE(
		DirectLightingSettings, enabled, allLampsCastShadows, shadows, dominantLight, stochastic, mode, filter, samples, lampSize, sunSoftness, fixtureClearance,
		sizeByReach, characterReceivers, characterCasters, contactShadows, colouredShadows, glowLamps, contactLength, microShadows, glowStrength, authoredFill)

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
		toggle("shadows", values.shadows);
		toggle("dominantLight", values.dominantLight);
		toggle("stochastic", values.stochastic);
		bool smooth = true;
		toggle("denoise", smooth);
		if (!smooth)
			values.mode = ReconstructionMode::Off;
		ReadReconstructionMode(input, "mode", values.mode);
		ReadReconstructionFilter(input, "filter", values.filter, values.filter.kFrames.maximum);
		toggle("sizeByReach", values.sizeByReach);
		toggle("characterReceivers", values.characterReceivers);
		toggle("characterCasters", values.characterCasters);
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
		static constexpr float kDefaultDistance = 8192.0f;
		static constexpr NativeFilterSettings kDiffuseNative{
			.spatialStrength = 0.75f, .historyWeight = 1.f, .normalAgreement = 0.8f, .depthTolerance = 0.01f, .historyFrames = 8 };
		static constexpr NativeFilterSettings kAONative{
			.spatialStrength = 2.f, .historyWeight = 0.8f, .normalAgreement = 0.5f, .depthTolerance = 0.05f, .historyFrames = 32 };
		static constexpr NativeFilterSettings kReflectionNative{
			.spatialStrength = 2.f, .historyWeight = 0.9f, .normalAgreement = 0.69f, .depthTolerance = 0.035f, .historyFrames = 2 };

		static constexpr uint32_t kLastMaterialView = DX12Native::kViewPrimaryMatch;
		uint32_t materialView = 0;
		bool enableGI = true;
		bool enableReflections = true;
		bool waterReflections = true;
		bool offscreenGI = true;
		bool offscreenReflections = true;
		bool secondaryShadows = true;
		bool glossyReflectionsOnly = true;
		bool reflectionEdgeGlow = true;
		float giStrength = 1.50f;
		float reflectionStrength = 1.50f;
		float giDistance = kDefaultDistance;
		float reflectionDistance = kDefaultDistance;
		float maxRoughness = 0.50f;
		AmbientOcclusion occlusion = AmbientOcclusion::RayTraced;
		float aoRadius = 64.0f;
		float aoStrength = 1.0f;
		float waterReflectionStrength = 0.60f;
		float reflectionGlossiness = 0.70f;
		IlluminationSampling giTrace;
		IlluminationSampling reflectionTrace{ .checkerboard = true, .quarter = false };
		IlluminationSampling aoTrace{ .checkerboard = true, .quarter = true };
		ReconstructionMode giMode = ReconstructionMode::Native, aoMode = ReconstructionMode::Performance, reflectionMode = ReconstructionMode::Performance;
		NativeFilterSettings giNative = kDiffuseNative, reflectionNative = kReflectionNative, aoNative = kAONative;
		DirectLightingSettings direct;
		bool operator==(const IlluminationSettings&) const = default;

		/** @brief The depth diagnostic reads the primary distance directly, without a material pass. */
		bool NeedsMaterials() const
		{
			return direct.enabled || TraceGI() || (enableReflections && (reflectionStrength > 0 || TraceWater())) ||
			       (materialView && materialView != DX12Native::kViewPrimaryMatch);
		}
		bool NeedsPrimaryDepth() const { return NeedsMaterials() || (occlusion != AmbientOcclusion::Off && aoStrength > 0) || materialView; }
		bool TraceSecondaryShadows() const { return secondaryShadows && direct.shadows; }
		bool TraceGI() const { return enableGI && giStrength > 0; }
		bool TraceWater() const { return enableReflections && waterReflections && waterReflectionStrength > 0; }
		bool TraceAO() const { return occlusion == AmbientOcclusion::RayTraced && aoStrength > 0; }

		/** @brief Round to hundredths without changing the default when it passes through JSON. */
		void QuantizeWaterStrength()
		{
			waterReflectionStrength = std::round(waterReflectionStrength * 100.f) / 100.f;
		}

		/** @brief Both AO modes require this frame's DXR distance. Only traced AO requires the secondary pass. */
		bool ReplacesVanillaAO(bool compositeReady, bool primaryReady, bool tracedAOReady) const
		{
			return compositeReady && primaryReady && aoStrength > 0 &&
			       (occlusion == AmbientOcclusion::ScreenSpace || (TraceAO() && tracedAOReady));
		}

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
			auto lighting = direct;
			lighting.mode = old.direct.mode;
			lighting.filter = old.direct.filter;
			lighting.samples = old.direct.samples;
			uint32_t mask = lighting != old.direct ? kHitGI | kHitReflection : 0u;
			if (direct.characterReceivers != old.direct.characterReceivers)
				mask |= kHitAO;
			if (TraceGI() != old.TraceGI() || giMode != old.giMode || giTrace != old.giTrace || giNative != old.giNative || giStrength != old.giStrength ||
				giDistance != old.giDistance || offscreenGI != old.offscreenGI || secondaryShadows != old.secondaryShadows)
				mask |= kHitGI;
			if (occlusion != old.occlusion || aoMode != old.aoMode || aoTrace != old.aoTrace || aoNative != old.aoNative ||
				aoRadius != old.aoRadius || aoStrength != old.aoStrength)
				mask |= kHitAO;
			if (enableReflections != old.enableReflections || reflectionMode != old.reflectionMode || reflectionTrace != old.reflectionTrace ||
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
		IlluminationSettings, materialView, enableGI, enableReflections, waterReflections, offscreenGI, offscreenReflections,
		secondaryShadows, glossyReflectionsOnly, reflectionEdgeGlow, giStrength, reflectionStrength, giDistance, reflectionDistance,
		maxRoughness, giTrace, reflectionTrace, giMode, aoMode, reflectionMode,
		occlusion, aoRadius, aoStrength, waterReflectionStrength, reflectionGlossiness, aoTrace, giNative, reflectionNative, aoNative, direct)

	/** @brief Load valid overrides individually, falling back to defaults for missing or malformed values. */
	inline void from_json(const nlohmann::json& input, IlluminationSettings& values)
	{
		values = {};
		if (!input.is_object())
			return;
		values.direct = input.value("direct", DirectLightingSettings{});
		if (const auto view = input.find("materialView"); view != input.end() && view->is_number_integer() &&
			*view >= 0 && *view <= IlluminationSettings::kLastMaterialView)
			values.materialView = view->get<uint32_t>();
		const auto trace = [&](const char* key, auto& value) {
			if (const auto it = input.find(key); it != input.end() && it->is_object())
				from_json(*it, value);
		};
		trace("aoTrace", values.aoTrace);
		trace("giTrace", values.giTrace);
		trace("reflectionTrace", values.reflectionTrace);
		const auto readFloat = [](const nlohmann::json& object, const char* key, float& value, Util::Range range) {
			if (const auto it = object.find(key); it != object.end() && it->is_number())
				value = Util::ClampFinite(it->get<float>(), range.minimum, range.maximum, value);
		};
		const auto filter = [&](const char* modeKey, ReconstructionMode& mode, const char* filterKey, NativeFilterSettings& tuning,
								const NativeFilterSettings& legacy, uint32_t maxFrames = NativeFilterSettings::kFrames.maximum) {
			ReadReconstructionMode(input, modeKey, mode);
			if (!input.contains(modeKey) && input.contains(filterKey)) {
				// Recognize old partial presets against the defaults they were written with.
				NativeFilterSettings previous{ .normalAgreement = 0.3f, .depthTolerance = 0.01f, .historyFrames = maxFrames };
				ReadReconstructionFilter(input, filterKey, previous, maxFrames);
				if (previous == legacy)
					return;
			}
			ReadReconstructionFilter(input, filterKey, tuning, maxFrames);
		};
		constexpr NativeFilterSettings oldGI{ .historyFrames = 3 };
		constexpr NativeFilterSettings oldReflection{ .historyWeight = 0.8f, .historyFrames = 8 };
		filter("giMode", values.giMode, "giNative", values.giNative, oldGI);
		filter("aoMode", values.aoMode, "aoNative", values.aoNative, {});
		filter("reflectionMode", values.reflectionMode, "reflectionNative", values.reflectionNative, oldReflection, NativeFilterSettings::kReflectionFrames);
		if (const auto direct = input.find("direct"); direct == input.end() || !direct->contains("mode")) {
			if (direct == input.end() || !direct->contains("filter")) {
				constexpr NativeFilterSettings oldShadows{ .spatialStrength = 1.5f, .historyWeight = 0.15f, .depthTolerance = 0.006f };
				auto shadowFilter = oldShadows;
				ReadReconstructionFilter(input, "shadowNative", shadowFilter, NativeFilterSettings::kFrames.maximum);
				if (shadowFilter != oldShadows)
					values.direct.filter = shadowFilter;
			}
			ReadTraceToggle(input, "stochasticShadows", values.direct.stochastic);
			ReadTraceToggle(input, "dominantLight", values.direct.dominantLight);
			if (direct == input.end() || !direct->contains("lampSize"))
				readFloat(input, "emitterRadius", values.direct.lampSize, values.direct.kLampSize);
			if (direct == input.end() || !direct->contains("sunSoftness"))
				readFloat(input, "angularRadius", values.direct.sunSoftness, values.direct.kSunSoftness);
		}
		const auto slider = [&](const char* key, float& value, Util::Range range) {
			readFloat(input, key, value, range);
		};
		slider("waterReflectionStrength", values.waterReflectionStrength, values.kRoughness);
		slider("reflectionGlossiness", values.reflectionGlossiness, values.kRoughness);
		values.QuantizeWaterStrength();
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
		uint32_t active = 0, checker = 0, reconstruct = 0, quarter = 0;

		explicit IlluminationPlan(const IlluminationSettings& settings)
		{
			using namespace DX12Native;
			const auto add = [&](uint32_t signal, const IlluminationSampling& options, ReconstructionMode mode) {
				active |= signal;
				if (mode != ReconstructionMode::Off)
					reconstruct |= signal;
				if (options.quarter)
					quarter |= signal;
				if (options.checkerboard)
					checker |= signal;
			};
			if (settings.TraceGI())
				add(kHitGI, settings.giTrace, settings.giMode);
			if (settings.TraceAO())
				add(kHitAO, settings.aoTrace, settings.aoMode);
			if (settings.enableReflections && (settings.reflectionStrength > 0 || settings.TraceWater()))
				add(kHitReflection, settings.reflectionTrace, settings.reflectionMode);
		}

		/** @brief Only allocate fallback textures for requested channels the main reconstruction could not handle. */
		uint32_t FallbackOutputs(uint32_t finished) const
		{
			using namespace DX12Native;
			const auto native = reconstruct & ~finished;
			return (native & kHitReflection) | ((native & (kHitGI | kHitAO)) ? kHitGI : 0u);
		}
	};
}
