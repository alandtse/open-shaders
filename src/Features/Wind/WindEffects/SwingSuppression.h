#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

/** @brief Debounces repeated melee swing events so one swing emits one wind impulse. */
class SwingSuppression final
{
public:
	/** @brief Tag bits for the sources that can announce one swing: two animation events, the VR swing callback and the VR power attack. */
	static constexpr std::uint8_t kCollisionAddBit = 1;
	static constexpr std::uint8_t kHitFrameBit = 2;
	static constexpr std::uint8_t kVrCallbackBit = 4;
	static constexpr std::uint8_t kVrPowerAttackBit = 8;

	/** @brief True when a swing carrying a_tag at a_nowSeconds should emit an impulse for a_actor; a zero tag only resets the actor. */
	[[nodiscard]] bool Begin(std::uint32_t a_actor, std::uint8_t a_tag, double a_nowSeconds) noexcept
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
		const double elapsed = a_nowSeconds - slot->emittedAt;
		if (slot->tags && elapsed < kRetriggerWindowSeconds && (!(slot->tags & a_tag) || elapsed < kSameSwingWindowSeconds)) {
			slot->tags |= a_tag;
			return false;
		}
		*slot = { a_actor, a_nowSeconds, a_tag };
		return true;
	}

	/** @brief Clears every tracked actor so the next swing emits again. */
	void Reset() noexcept { entries = {}; }

private:
	struct Entry
	{
		std::uint32_t actor{};
		double emittedAt{};
		std::uint8_t tags{};
	};
	static constexpr std::size_t kCapacity = 64;
	static constexpr double kRetriggerWindowSeconds = 1.5;
	static constexpr double kSameSwingWindowSeconds = 0.15;
	std::array<Entry, kCapacity> entries{};
};
