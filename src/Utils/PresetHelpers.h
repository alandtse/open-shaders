#pragma once

#include <array>
#include <cstddef>
#include <span>

namespace Util
{
	/**
	 * @brief Returns the zero-based index of the first entry in @p a_presets satisfying @p a_matches, or -1 if none match.
	 */
	template <class Entry, class Pred>
	[[nodiscard]] constexpr int MatchPreset(std::span<const Entry> a_presets, Pred&& a_matches)
	{
		for (size_t i = 0; i < a_presets.size(); ++i) {
			if (a_matches(a_presets[i]))
				return static_cast<int>(i);
		}
		return -1;
	}

	template <class Entry, size_t N, class Pred>
	[[nodiscard]] constexpr int MatchPreset(const std::array<Entry, N>& a_presets, Pred&& a_matches)
	{
		return MatchPreset(std::span<const Entry>{ a_presets }, static_cast<Pred&&>(a_matches));
	}
}
