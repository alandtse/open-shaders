#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <numbers>

namespace NativeLLF::Policy
{
	/** @brief Frames an unobserved authored light remains cached. */
	inline constexpr uint32_t kMetadataRetentionFrames = 120;
	/** @brief Capacity multiplier for cached authored light metadata. */
	inline constexpr uint32_t kMetadataCapacityMultiplier = 4;

	/** @brief Authored engine properties cached for one light. */
	struct AuthoredLight
	{
		uint32_t formID = 0;
		bool inverseSquare = false, spot = false, linear = false;
		float cutoff = 1.0f, size = 1.0f;
		bool castsShadow = false;
		float coneFov = 90.0f;
		bool flickers = false;
		bool portalStrict = false;
		float movementAmplitude = 0.0f;
	};

	/** @brief Builds sanitized authored light metadata from engine inputs. */
	inline AuthoredLight MakeAuthoredLight(uint32_t formID, bool inverseSquare, bool spot, float cutoff, float fov, bool linear = false, bool castsShadow = false)
	{
		return { formID, inverseSquare, spot, linear,
			std::isfinite(cutoff) ? std::clamp(cutoff, 0.01f, 1.0f) : 1.0f,
			std::isfinite(fov) ? std::clamp(fov >= 50.0f ? std::numbers::sqrt2_v<float> : fov, 0.01f, 50.0f) : 1.0f,
			castsShadow, std::isfinite(fov) && fov >= 10.0f ? std::clamp(fov, 10.0f, 170.0f) : 90.0f };
	}

	/** @brief Reports whether cached metadata has not been seen within the retention window. */
	constexpr bool Expired(uint32_t current, uint32_t lastSeen)
	{
		return current - lastSeen > kMetadataRetentionFrames;
	}

	/// A missing portal graph alone is common outside. Only a restricted, placed light waits for room assignment.
	constexpr bool AwaitingRoom(bool interior, bool carried, bool authoredStrict, bool engineStrict, bool hasRooms) noexcept
	{
		return !hasRooms && !carried && (authoredStrict || (interior && engineStrict));
	}

	/// A first-person pass can see the equipped light before either version enters the world's active lists.
	template <class Identities>
	bool NeedsFirstPersonLight(const Identities& seen, uint64_t first, uint64_t third)
	{
		return first && !seen.contains(first) && (!third || !seen.contains(third));
	}

	/// The lodDimmer a light is lit with: a shadow light's zero marks it outside the engine's shadow maps, not a fade.
	template <class IsShadowLight>
	inline constexpr float LitLodDimmer(float a_lodDimmer, IsShadowLight&& a_isShadowLight)
	{
		return a_lodDimmer == 0.0f && a_isShadowLight() ? 1.0f : a_lodDimmer;
	}
}
