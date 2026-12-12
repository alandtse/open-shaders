#pragma once

#include "WakeRateLimiter.h"

#include <array>
#include <atomic>
#include <mutex>

namespace ScreenSpacePhysicalParticles
{
	/** @brief Adds projectile wakes to the SSPP wind field; core Wind owns cast, impact and dragon forces. */
	class GameForceSources final
	{
	public:
		struct Settings
		{
			float missileForce{ 0.35F };
			float arrowForce{ 0.35F };
			float grenadeForce{ 0.75F };
			float beamForce{ 0.2F };
			float flameForce{ 0.2F };
			float coneForce{ 0.25F };
			float barrierForce{ 0.25F };
		};
		struct Statistics
		{
			std::uint32_t wakes{};
			std::uint32_t dropped{};
		};
		static GameForceSources& GetSingleton() noexcept;
		/** @brief Observes every projectile type through core Wind's projectile hooks; does nothing without Wind. */
		void DataLoaded();
		/** @brief Publishes the projectile wake strengths and arms or disarms the observers. */
		void Update(bool a_active);
		/** @brief Clears the wake rate limiter and counters. */
		void Reset();
		/** @brief Adds a wake behind a moving projectile when its rate limit allows. */
		void OnProjectileUpdate(RE::Projectile& a_projectile, float a_delta);
		/** @brief Wake and dropped counters since the last reset. */
		Statistics Counters() const noexcept;
		Settings settings{};

	private:
		bool Accept(std::uint64_t a_identity);
		WakeRateLimiter recent;
		std::mutex recentMutex;
		std::atomic_bool active{};
		std::array<std::atomic<float>, 7> projectileForces{};
		std::atomic_bool recordsReady{};
		std::atomic_uint32_t wakes{}, dropped{};
	};
}
