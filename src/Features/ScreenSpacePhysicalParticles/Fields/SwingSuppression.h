#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>

namespace ScreenSpacePhysicalParticles
{
	/** @brief Debounces repeated melee swing events so one swing emits one wind impulse. */
	class SwingSuppression final
	{
	public:
		using Clock = std::chrono::steady_clock;

		/** @brief True when a swing carrying a_tag at a_now should emit an impulse for a_actor; a zero tag only resets the actor. */
		[[nodiscard]] bool Begin(std::uint32_t a_actor, std::uint8_t a_tag, Clock::time_point a_now) noexcept
		{
			auto* slot = &entries.front();
			for (auto& entry : entries) {
				if (entry.actor == a_actor) {
					slot = &entry;
					break;
				}
				if (entry.emittedAt < slot->emittedAt)
					slot = &entry;
			}
			if (slot->actor != a_actor)
				*slot = { a_actor };
			if (a_tag == 0) {
				slot->tags = 0;
				return false;
			}
			const auto elapsed = a_now - slot->emittedAt;
			if (slot->tags && elapsed < kRetriggerWindow && (!(slot->tags & a_tag) || elapsed < kSameSwingWindow)) {
				slot->tags |= a_tag;
				return false;
			}
			*slot = { a_actor, a_now, a_tag };
			return true;
		}

		void Reset() noexcept { entries = {}; }

	private:
		struct Entry
		{
			std::uint32_t actor{};
			Clock::time_point emittedAt{};
			std::uint8_t tags{};
		};
		static constexpr std::size_t kCapacity = 64;
		static constexpr auto kRetriggerWindow = std::chrono::milliseconds(1500);
		static constexpr auto kSameSwingWindow = std::chrono::milliseconds(150);
		std::array<Entry, kCapacity> entries{};
	};
}
