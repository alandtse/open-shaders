#pragma once

#include <algorithm>
#include <cstdint>

namespace ScreenSpacePhysicalParticles::Core
{
	/** @brief Times how long the particle pool has provably been empty, from delayed GPU counter readbacks. */
	class IdleTracker
	{
	public:
		/**
		 * @brief Records what a counter readback saw.
		 * @param a_epoch Particle request epoch the sampled frame was submitted with.
		 */
		void Observe(std::uint32_t a_epoch, bool a_empty) noexcept
		{
			observedEpoch = a_epoch;
			observedEmpty = a_empty;
		}

		/**
		 * @brief Advances the empty time, restarting it while particles exist or a newer request may have created some.
		 * @param a_epoch Current particle request epoch.
		 * @param a_busy True while work is queued that no readback can have counted yet.
		 */
		double Advance(std::uint32_t a_epoch, bool a_busy, float a_deltaTime) noexcept
		{
			emptySeconds = a_busy || !observedEmpty || observedEpoch != a_epoch ? 0.0 : emptySeconds + a_deltaTime;
			return emptySeconds;
		}

		[[nodiscard]] double EmptySeconds() const noexcept { return emptySeconds; }
		void Reset() noexcept { *this = {}; }

	private:
		double emptySeconds{};
		std::uint32_t observedEpoch{};
		bool observedEmpty{};
	};

	/** @brief Bounds the lifetime of records that keep the one they were created with, while the configured lifetime changes. */
	class ResidentLifetime
	{
	public:
		/** @brief Notes the lifetime of records created at a_now; call every frame that may create some. */
		void Record(float a_now, float a_lifetime) noexcept
		{
			newest = std::max(newest, a_lifetime);
			if (newest < longest && a_now < longestExpiry)
				return;
			longest = newest;
			longestExpiry = a_now + longest;
			newest = 0.0F;
		}

		/** @brief At least the lifetime of every record that has not expired. */
		[[nodiscard]] float Seconds() const noexcept { return longest; }
		void Reset() noexcept { *this = {}; }

	private:
		float longest{};
		float longestExpiry{};
		float newest{};
	};
}
