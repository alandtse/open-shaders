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
		bool startsUnlit = false;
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

	/// Exteriors and many interiors have no rooms, so a restricted light waits for its room only in a cell that has any.
	constexpr bool AwaitingRoom(bool cellHasRooms, bool carried, bool authoredStrict, bool engineStrict, bool hasRooms) noexcept
	{
		return cellHasRooms && !hasRooms && !carried && (authoredStrict || engineStrict);
	}

	/** @brief Admits a placed light the engine has not lit, until the engine has attached its cell and model and decides. */
	constexpr bool PlacedLightShines(bool startsUnlit, bool attached) noexcept
	{
		return !startsUnlit && !attached;
	}

	/** @brief The two engine views of the equipped light share one world emitter. */
	struct EquippedLights
	{
		uint64_t first = 0, third = 0;
		bool supplemental = false;

		[[nodiscard]] constexpr bool Contains(uint64_t id) const noexcept
		{
			return id && (id == first || id == third);
		}

		/** @brief Prefer an active first-person emitter, then the active body, then the attached fallback. */
		[[nodiscard]] constexpr uint64_t Select(bool firstValid, bool thirdValid) const noexcept
		{
			if (third && thirdValid && (!first || !firstValid || supplemental))
				return third;
			return firstValid ? first : 0;
		}
	};

	/// The lodDimmer a light is lit with: a shadow light's zero marks it outside the engine's shadow maps, not a fade.
	/// Traced lamps light from off screen, where the engine leaves zero in a light until its first time in view.
	template <class IsShadowLight>
	inline constexpr float LitLodDimmer(float a_lodDimmer, bool a_tracedVisibility, IsShadowLight&& a_isShadowLight)
	{
		return a_lodDimmer == 0.0f && (a_tracedVisibility || a_isShadowLight()) ? 1.0f : a_lodDimmer;
	}
}
