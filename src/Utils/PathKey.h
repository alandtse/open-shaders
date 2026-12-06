#pragma once

#include <Windows.h>
#include <filesystem>
#include <string>

namespace Util
{
	/**
	 * @brief A path's identity on a case-insensitive Windows volume.
	 *
	 * Normalizes separators like FixFilePath, then upper-cases with the invariant, non-linguistic mapping
	 * the file system uses, so names that differ only in case (non-ASCII letters included) share a key.
	 */
	inline std::wstring FileSystemPathKey(const std::filesystem::path& a_path)
	{
		const std::wstring generic = a_path.lexically_normal().generic_wstring();
		if (generic.empty())
			return generic;
		std::wstring key(generic.size(), L'\0');
		const int written = LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_UPPERCASE, generic.data(), static_cast<int>(generic.size()),
			key.data(), static_cast<int>(key.size()), nullptr, nullptr, 0);
		if (written <= 0)
			return generic;
		key.resize(static_cast<size_t>(written));
		return key;
	}
}
