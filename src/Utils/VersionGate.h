#pragma once

#include <optional>

namespace Util
{
	/**
	 * @brief True when a version was read and is below the minimum, or when it is unreadable and @p a_blockUnreadable is set.
	 * @tparam Version Any lexicographically ordered version type (e.g. REL::Version).
	 */
	template <class Version>
	[[nodiscard]] constexpr bool IsBelowMinimum(const std::optional<Version>& a_found, const Version& a_minimum, bool a_blockUnreadable = false)
	{
		return a_found ? *a_found < a_minimum : a_blockUnreadable;
	}
}
