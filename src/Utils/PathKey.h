#pragma once

#include <Windows.h>
#include <cwctype>
#include <filesystem>
#include <string>
#include <system_error>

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
		std::wstring key = a_path.lexically_normal().generic_wstring();
		if (key.empty())
			return key;
		const auto map = [&](wchar_t* a_dest, int a_size) {
			return LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_UPPERCASE, key.data(), static_cast<int>(key.size()), a_dest, a_size, nullptr, nullptr, 0);
		};
		if (const int size = map(nullptr, 0); size > 0) {
			std::wstring mapped(static_cast<size_t>(size), L'\0');
			if (map(mapped.data(), size) == size)
				return mapped;
		}
		for (auto& c : key)
			c = static_cast<wchar_t>(std::towupper(c));
		return key;
	}

	/**
	 * @brief Whether a_testPath lies within (or equals) a_basePath after collapsing "." and ".." segments.
	 *
	 * Lexical only: resolving symlinks rejects legitimate files behind MO2/Vortex virtual trees and
	 * directory junctions. Components compare case-insensitively like the file system.
	 */
	inline bool IsPathWithinDirectory(const std::filesystem::path& a_basePath, const std::filesystem::path& a_testPath)
	{
		if (a_basePath.empty() || a_testPath.empty())
			return false;

		std::error_code ec;
		const auto base = std::filesystem::absolute(a_basePath, ec).lexically_normal();
		if (ec)
			return false;
		const auto test = std::filesystem::absolute(a_testPath, ec).lexically_normal();
		if (ec)
			return false;

		auto baseIt = base.begin();
		auto testIt = test.begin();
		for (; baseIt != base.end(); ++baseIt, ++testIt) {
			// lexically_normal leaves a trailing empty component on a directory path.
			if (baseIt->empty())
				break;
			if (testIt == test.end())
				return false;
			const auto& left = baseIt->native();
			const auto& right = testIt->native();
			if (left.size() != right.size() ||
				CompareStringOrdinal(left.data(), static_cast<int>(left.size()), right.data(), static_cast<int>(right.size()), TRUE) != CSTR_EQUAL)
				return false;
		}
		return true;
	}
}
