#pragma once
#include "Features/LightLimitFix.h"
#include "RE/T/TESObjectLIGH.h"
#include "Utils/PointLightFlags.h"

#include <algorithm>
#include <numbers>

struct LLFCommon
{
	enum class TES_LIGHT_FLAGS_EXT
	{
		kInverseSquare = 1 << 14,
		kLinear = 1 << 15
	};

	struct RuntimeLightDataExt
	{
		stl::enumeration<PointLightFlags::Flags> flags;
		float cutoffOverride;
		RE::FormID lighFormId;
		RE::NiColor diffuse;
		float radius;
		float pad1C;
		float size;
		float fade;
		std::uint32_t unk138;

		/**
		 * @brief Retrieves the ISL extension data from a NiLight's runtime data region.
		 * @param niLight The NiLight whose runtime data to reinterpret.
		 * @return Pointer to the RuntimeLightDataExt overlay.
		 */
		static RuntimeLightDataExt* Get(RE::NiLight* niLight)
		{
			return reinterpret_cast<RuntimeLightDataExt*>(&niLight->GetLightRuntimeData());
		}
	};

	/** @brief Initialize the shared engine extension fields from the authored light form. */
	static void InitializeRuntimeLightData(RE::NiLight* niLight, const RE::TESObjectLIGH* ligh)
	{
		const auto runtimeData = RuntimeLightDataExt::Get(niLight);
		runtimeData->flags.set(PointLightFlags::Flags::Initialised);
		if (ligh->data.flags.any(static_cast<RE::TES_LIGHT_FLAGS>(TES_LIGHT_FLAGS_EXT::kInverseSquare)))
			runtimeData->flags.set(PointLightFlags::Flags::InverseSquare);
		if (ligh->data.flags.any(static_cast<RE::TES_LIGHT_FLAGS>(TES_LIGHT_FLAGS_EXT::kLinear)))
			runtimeData->flags.set(PointLightFlags::Flags::Linear);
		if (ligh->data.flags.any(RE::TES_LIGHT_FLAGS::kSpotlight, RE::TES_LIGHT_FLAGS::kSpotShadow)) {
			runtimeData->flags.set(PointLightFlags::Flags::Spot);
			runtimeData->flags.reset(PointLightFlags::Flags::OmniDirectional);
		} else {
			runtimeData->flags.reset(PointLightFlags::Flags::Spot);
			runtimeData->flags.set(PointLightFlags::Flags::OmniDirectional);
		}
		runtimeData->cutoffOverride = std::clamp(ligh->data.fallofExponent, 0.01f, 1.f);
		runtimeData->lighFormId = ligh->formID;
		const float size = ligh->data.fov >= 50.0f ? std::numbers::sqrt2_v<float> : ligh->data.fov;
		runtimeData->size = std::clamp(size, 0.01f, 50.0f);
	}
};