#pragma once

#include <algorithm>
#include <cstdint>
#include <utility>
#include <vector>

/** @brief Bookkeeping for draws that stand in for the game's own sprites; free of engine calls so it can be tested alone. */
namespace ScreenSpacePhysicalParticles::ReplacedSprites
{
	/** @brief Frames without an update after which a tracked effect is forgotten. */
	inline constexpr std::uint32_t kMaximumMissedFrames = 30;
	/** @brief Frames the sprites stay hidden after the last pick. */
	inline constexpr std::uint32_t kHiddenFrames = 2;
	/** @brief A replaced effect counts as this much nearer, so two effects at a limit do not swap back and forth. */
	inline constexpr float kReplacedDistanceScale = 0.9F;

	/** @brief Distance by which effects compete for being replaced. */
	[[nodiscard]] constexpr float RankDistance(float a_distance, bool a_replaced) noexcept { return a_distance * (a_replaced ? kReplacedDistanceScale : 1.0F); }

	/**
	 * @brief Forgets effects the game stopped updating; call once per drawn frame. None age while time stands still.
	 * @param a_effects Elements with a `missedFrames` member, which every update sets to zero.
	 */
	template <class T>
	void AgeTracked(std::vector<T>& a_effects, bool a_timeStopped)
	{
		if (a_timeStopped)
			return;
		std::erase_if(a_effects, [](const T& effect) { return effect.missedFrames >= kMaximumMissedFrames; });
		for (auto& effect : a_effects)
			++effect.missedFrames;
	}

	/**
	 * @brief The particle systems whose sprites the world pass leaves out. Render thread only.
	 *
	 * They are picked a frame before their replacement is drawn, so each one shows either its sprites or its replacement.
	 */
	template <class T>
	class HiddenSystems
	{
	public:
		/** @brief True when the sprites of @p a_system, which the game is about to draw in @p a_frame, must be left out. */
		[[nodiscard]] bool Skip(const T* a_system, std::uint32_t a_frame) noexcept
		{
			const auto entry = a_frame - pickedFrame <= kHiddenFrames ? std::ranges::find(entries, a_system, &Entry::system) : entries.end();
			if (entry == entries.end())
				return false;
			entry->skipped = true;
			return true;
		}
		/** @brief The systems left out by @p a_frame, which now need drawing; a picked system the game no longer draws is not among them. None stay hidden until the next Pick. */
		[[nodiscard]] std::vector<const T*> Take(std::uint32_t a_frame)
		{
			std::vector<const T*> skipped;
			for (const auto& entry : std::exchange(entries, {}))
				if (entry.skipped && a_frame - pickedFrame <= kHiddenFrames)
					skipped.push_back(entry.system);
			return skipped;
		}
		/** @brief Hides the sprites of @p a_systems from the next world pass on. */
		void Pick(const std::vector<const T*>& a_systems, std::uint32_t a_frame)
		{
			entries.clear();
			for (const auto* system : a_systems)
				entries.push_back({ system });
			pickedFrame = a_frame;
		}
		[[nodiscard]] std::size_t Count() const noexcept { return entries.size(); }

	private:
		struct Entry
		{
			const T* system{};
			bool skipped{};
		};
		std::vector<Entry> entries;
		std::uint32_t pickedFrame{};
	};
}
