#pragma once

#include <cstdint>

namespace RE
{
	struct BSAnimationGraphEvent;
}

namespace ScreenSpacePhysicalParticles
{
	class WindField;

	class WeaponForceSource
	{
	public:
		float strength{ 120.0F };
		float radius{ 90.0F };

		/** @brief Installs the animation-graph event sinks on characters and the player. */
		static void InstallHooks();
		/** @brief Queues a wind impulse for a melee swing event, subject to per-actor suppression. */
		static void OnAnimationEvent(const RE::BSAnimationGraphEvent& a_event);
		/** @brief Publishes the current swing settings and drains queued swings into the wind field. */
		void Update(float a_deltaTime, WindField& a_field);
		/** @brief Clears the suppression state and pending swings. */
		void Reset();
	};
}
