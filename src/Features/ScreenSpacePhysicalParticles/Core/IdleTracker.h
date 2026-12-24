#pragma once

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
}
