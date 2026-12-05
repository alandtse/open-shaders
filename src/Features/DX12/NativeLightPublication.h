#pragma once

#include "FullShadowLightConsolidation.h"

#include <bit>

namespace DX12Native
{
	inline constexpr uint32_t kDefaultLightObservationFrames = 30;
	inline constexpr uint32_t kMaxLightObservationFrames = 120;
	inline constexpr uint32_t kLightRecordsPerEmitter = 4;
	using PackedNativeLight = std::array<std::array<float, 4>, kLightRecordsPerEmitter>;

	// Fog visibility is binary. Positive emission may vary without changing
	// the ray, but a change in eligibility, origin, reach, cone or exclusion
	// radius must invalidate the corresponding indexed historical bit.
	inline bool SameFogOcclusion(const PackedNativeLight& a, const PackedNativeLight& b)
	{
		return a[0] == b[0] && a[2] == b[2] && a[3][0] == b[3][0] &&
			(a[1][0] > 0.0f) == (b[1][0] > 0.0f);
	}

	struct NativeLightSettings
	{
		uint32_t unify = kDefaultRuntimeUnificationRadius;
		uint32_t exclude = kDefaultPreparedExclusionRadius;
		bool operator==(const NativeLightSettings&) const = default;
	};

	/** @brief Frame-wrap-safe periodic observation; zero is sanitized to one. */
	constexpr bool NativeLightObservationDue(uint32_t frame, uint32_t previous, uint32_t interval)
	{
		return uint32_t(frame - previous) >= std::clamp(interval, 1u, kMaxLightObservationFrames);
	}

	template <class Light>
	bool SameNativeLightInventory(std::span<const Light> a, std::span<const Light> b)
	{
		return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](const auto& x, const auto& y) {
			if constexpr (requires { x.nativeSpot; x.nativeShadowEligible; }) {
				if (x.nativeShadowEligible != y.nativeShadowEligible || x.nativeSpot.x != y.nativeSpot.x || x.nativeSpot.y != y.nativeSpot.y || x.nativeSpot.z != y.nativeSpot.z || x.nativeSpot.w != y.nativeSpot.w)
					return false;
			}
			return SamePreparedShadowLight(x, y) && x.runtimeIdentity == y.runtimeIdentity && x.unifiedCount == y.unifiedCount;
		});
	}

	/** @brief RayQuery t2 ABI: position, emission, cone and represented emitter count. */
	template <class Light>
	PackedNativeLight PackNativeLight(const Light& light)
	{
		float strength = std::max(light.color.x, 0.0f) * 0.2126f +
		                 std::max(light.color.y, 0.0f) * 0.7152f +
		                 std::max(light.color.z, 0.0f) * 0.0722f;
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
