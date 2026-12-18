#pragma once

#include "FullShadowLightConsolidation.h"
#include "Utils/MathUtils.h"

#include <bit>

namespace DX12Native
{
	/** @brief Default observation interval in frames for native lights. */
	inline constexpr uint32_t kDefaultLightObservationFrames = 30;
	/** @brief Maximum observation interval in frames for native lights. */
	inline constexpr uint32_t kMaxLightObservationFrames = 120;
	/** @brief Packed light records stored per emitter. */
	inline constexpr uint32_t kLightRecordsPerEmitter = 4;

	/** @brief Extends the light observation interval under applied governor pressure. */
	inline uint32_t AdaptiveLightObservationInterval(uint32_t base, double pressure)
	{
		base = std::clamp(base, 1u, kMaxLightObservationFrames);
		if (!std::isfinite(pressure))
			return base;
		const double scale = 1.0 + 3.0 * std::clamp(pressure, 0.0, 8.0) / 8.0;
		return std::min(kMaxLightObservationFrames, static_cast<uint32_t>(std::lround(double(base) * scale)));
	}
	/** @brief Packed per-emitter records for the RayQuery ABI. */
	using PackedNativeLight = std::array<std::array<float, 4>, kLightRecordsPerEmitter>;

	/** @brief Spatial settings controlling native light consolidation. */
	struct NativeLightSettings
	{
		uint32_t unify = kDefaultRuntimeUnificationRadius;
		uint32_t exclude = kDefaultPreparedExclusionRadius;
		/** @brief Compares two native light settings. */
		bool operator==(const NativeLightSettings&) const = default;
	};

	/** @brief Reports whether a native light observation is due at the given frame. */
	constexpr bool NativeLightObservationDue(uint32_t frame, uint32_t previous, uint32_t interval)
	{
		return uint32_t(frame - previous) >= std::clamp(interval, 1u, kMaxLightObservationFrames);
	}

	/** @brief Packs one emitter into the RayQuery light record layout. */
	template <class Light>
	PackedNativeLight PackNativeLight(const Light& light)
	{
		float strength = std::max(light.color.x, 0.0f) * static_cast<float>(Util::kRec709LuminanceRed) +
		                 std::max(light.color.y, 0.0f) * static_cast<float>(Util::kRec709LuminanceGreen) +
		                 std::max(light.color.z, 0.0f) * static_cast<float>(Util::kRec709LuminanceBlue);
		if constexpr (requires { light.nativeShadowEligible; }) {
			if (!light.nativeShadowEligible)
				strength = 0.0f;
		}
		PackedNativeLight result = { { { light.position.x, light.position.y, light.position.z, light.radius },
			{ strength * std::max(light.fade, 0.0f), light.emitterRadius * light.emitterRadius,
				std::max(light.emitterRadius, 0.0f), std::bit_cast<float>(light.referenceID) },
			{},
			{ float(std::max(1u, light.unifiedCount)), 0.0f, 0.0f, 0.0f } } };
		if constexpr (requires { light.nativeSpot; })
			result[2] = { light.nativeSpot.x, light.nativeSpot.y, light.nativeSpot.z, light.nativeSpot.w };
		return result;
	}
}
