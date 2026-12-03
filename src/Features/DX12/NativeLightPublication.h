#pragma once

#include "FullShadowLightConsolidation.h"

#include <bit>
#include <unordered_set>
#include <utility>

namespace DX12Native
{
	inline constexpr uint32_t kDefaultLightObservationFrames = 30;
	inline constexpr uint32_t kMaxLightObservationFrames = 120;
	inline constexpr uint32_t kLightRecordsPerEmitter = 4;
	using PackedNativeLight = std::array<std::array<float, 4>, kLightRecordsPerEmitter>;

	// Surface-only attenuation metadata; the fog publication keeps its 64-byte ABI.
	inline constexpr uint32_t kSurfaceLightRecordsPerEmitter = kLightRecordsPerEmitter + 1;
	using PackedNativeSurfaceLight = std::array<std::array<float, 4>, kSurfaceLightRecordsPerEmitter>;

	inline PackedNativeSurfaceLight PackNativeSurfaceLight(const PackedNativeLight& source,
		float fadeZone, float sizeBias, uint32_t flags, float peakEmission)
	{
		PackedNativeSurfaceLight result{};
		std::copy(source.begin(), source.end(), result.begin());
		result[kLightRecordsPerEmitter] = { fadeZone, sizeBias, std::bit_cast<float>(flags), peakEmission };
		return result;
	}
	static_assert(sizeof(PackedNativeSurfaceLight) == 80);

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
		bool additive = true;
		bool preserveShadowLights = false;
		bool operator==(const NativeLightSettings&) const = default;
	};

	// Preserve actual shadow-light identities before spatial consolidation.
	// A live placed shadow light replaces its prepared placeholder, not its emission twice.
	template <class Light, class Emitter>
	std::pair<std::vector<Light>, uint32_t> BuildNativeLightInventory(std::span<const Light> prepared,
		std::span<const Emitter> runtime, NativeLightSettings settings, size_t limit)
	{
		std::unordered_set<uint32_t> preparedIDs;
		std::vector<Light> supplemental;
		supplemental.reserve(runtime.size());
		for (const auto& light : prepared)
			if (light.referenceID)
				preparedIDs.insert(light.referenceID);
		if (!settings.preserveShadowLights) {
			for (const auto& emitter : runtime)
				if (!emitter.placedReference || !preparedIDs.contains(emitter.placedReference))
					supplemental.push_back(emitter.value);
			auto lights = ConsolidateFullShadowLights<Light>(prepared, supplemental, settings.unify, settings.exclude, settings.additive);
			lights.resize(std::min(lights.size(), limit));
			return { std::move(lights), uint32_t(prepared.size()) };
		}
		std::unordered_set<uint32_t> exactPlaced;
		std::vector<Light> exact, preparedSelection;
		for (const auto& emitter : runtime) {
			if (emitter.shadowLight && emitter.value.runtimeIdentity) {
				exact.push_back(emitter.value);
				if (emitter.placedReference)
					exactPlaced.insert(emitter.placedReference);
			} else if (!emitter.placedReference || !preparedIDs.contains(emitter.placedReference)) {
				supplemental.push_back(emitter.value);
			}
		}
		std::ranges::sort(exact, {}, &Light::runtimeIdentity);
		exact.resize(std::min(exact.size(), limit));
		for (const auto& light : prepared)
			if (!exactPlaced.contains(light.referenceID) && preparedSelection.size() < limit - exact.size())
				preparedSelection.push_back(light);
		auto lights = ConsolidateFullShadowLights<Light>(preparedSelection, supplemental,
			settings.unify, settings.exclude, settings.additive);
		const auto preparedCount = uint32_t(preparedSelection.size());
		lights.insert(lights.begin() + preparedCount, exact.begin(), exact.end());
		lights.resize(std::min(lights.size(), limit));
		return { std::move(lights), preparedCount };
	}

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
