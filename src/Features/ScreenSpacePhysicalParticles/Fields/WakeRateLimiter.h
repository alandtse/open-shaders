#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace ScreenSpacePhysicalParticles
{
	/** @brief Admits at most one wake per identity per interval. */
	class WakeRateLimiter final
	{
	public:
		/** @brief True when a_identity may emit again at a_nowMs, given a_intervalMs between wakes. */
		[[nodiscard]] bool Accept(std::uint64_t a_identity, std::uint64_t a_nowMs, std::uint64_t a_intervalMs) noexcept
		{
			for (auto& event : recent) {
				if (event.identity == a_identity) {
					if (a_nowMs - event.time < a_intervalMs)
						return false;
					event.time = a_nowMs;
					return true;
				}
			}
			recent[cursor++ % recent.size()] = { a_identity, a_nowMs };
			return true;
		}

		void Reset() noexcept
		{
			recent = {};
			cursor = 0;
		}

	private:
		struct Recent
		{
			std::uint64_t identity{};
			std::uint64_t time{};
		};
		std::array<Recent, 128> recent{};
		std::size_t cursor{};
	};
}
