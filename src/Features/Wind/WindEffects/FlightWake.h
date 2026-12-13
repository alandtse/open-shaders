#pragma once

#include "Features/Wind/TransientWindImpulse.h"
#include "Features/Wind/Wind.h"
#include "Utils/MathUtils.h"

#include <algorithm>
#include <cmath>
#include <optional>

namespace WindEffects
{
	/** @brief Proportions of the oriented-flow volume trailing one moving projectile. */
	struct FlightWakeShape
	{
		float radius{};
		float bowLength{};
		float wakeLength{};
	};

	/** @brief Havok velocity of a projectile, or its authored velocity while Havok reports none. */
	[[nodiscard]] inline RE::NiPoint3 GetProjectileVelocity(const RE::Projectile& a_projectile)
	{
		const auto& runtimeData = a_projectile.GetProjectileRuntimeData();
		return runtimeData.linearVelocity.Length() > Util::kStationarySpeedEpsilon ?
		           runtimeData.linearVelocity :
		           runtimeData.velocity;
	}

	/**
	 * @brief Builds one attached oriented-flow wake from a projectile motion sample.
	 * @param a_minimumSpeed Speed below which no wake is produced.
	 * @param a_fullStrengthSpeed Speed at which the wake reaches a_strength.
	 * @return No source when the sample is too slow or has no usable direction.
	 */
	[[nodiscard]] inline std::optional<Wind::TransientWindSourceSubmission> MakeFlightWake(
		const float3& a_position, const float3& a_velocity, float a_minimumSpeed,
		float a_fullStrengthSpeed, float a_strength, const FlightWakeShape& a_shape)
	{
		const float speed = a_velocity.Length();
		if (!std::isfinite(speed) || speed < a_minimumSpeed)
			return std::nullopt;
		const float3 direction = Util::SafeNormalize(a_velocity);
		if (direction.x == 0.0f && direction.y == 0.0f && direction.z == 0.0f)
			return std::nullopt;
		const float speedRange = std::max(a_fullStrengthSpeed - a_minimumSpeed, 1.0f);
		const float speedScale = std::clamp((speed - a_minimumSpeed) / speedRange, 0.0f, 1.0f);
		return Wind::TransientWindSourceSubmission{
			WindField::MakeOrientedFlow(a_position, direction, a_strength * speedScale,
				a_shape.radius, a_shape.bowLength, a_shape.wakeLength),
			Wind::TransientWindSourcePriority::Flight
		};
	}
}
