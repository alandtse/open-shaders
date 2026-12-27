// Self-contained string/path helpers.
//
// Header-only and dependency-free (no PCH, RE, or SKSE) so the pure logic can be
// unit-tested directly in tests/cpp. Heavier string formatting lives in Format.h.

#pragma once

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <istream>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace Util
{
	/** @brief Checks for one nonempty path component without separators, a drive prefix, or dot navigation. */
	inline bool IsSinglePathComponent(std::string_view name)
	{
		return !name.empty() && name.find_first_of("/\\:") == std::string_view::npos && name != "." && name != "..";
	}

	/** @brief Joins a relative path to a base, rejecting roots and parent navigation. */
	inline std::filesystem::path JoinRelativePath(const std::filesystem::path& base, const std::filesystem::path& path)
	{
		if (path.is_absolute() || path.has_root_path())
			throw std::invalid_argument("Path must be relative");
		for (const auto& part : path)
			if (part == "..")
				throw std::invalid_argument("Parent path components are not allowed");
		return base / path;
	}

	/** @brief Appends trimmed, nonempty lines after removing hash comments. */
	inline void ReadConfigLines(std::istream& stream, std::vector<std::string>& lines)
	{
		std::string line;
		while (std::getline(stream, line)) {
			line = line.substr(0, line.find('#'));
			const auto begin = line.find_first_not_of(" \t\r\n");
			if (begin != std::string::npos)
				lines.push_back(line.substr(begin, line.find_last_not_of(" \t\r\n") - begin + 1));
		}
	}

	/** Encodes a filesystem path as UTF-8 without narrowing Unicode filenames. */
	inline std::string PathToUtf8(const std::filesystem::path& path)
	{
		const auto text = path.u8string();
		return { reinterpret_cast<const char*>(text.data()), text.size() };
	}

	/**
	 * @brief Lowercases the ASCII letters in @p a_str, returning a new string.
	 *
	 * The C++ standard library has no whole-string lowercase, so this wraps the
	 * canonical std::tolower idiom. Locale-independent for ASCII; suitable for
	 * case-insensitive matching of asset paths.
	 *
	 * @param a_str Input text.
	 * @return A lowercased copy of @p a_str.
	 */
	inline std::string ToLowerAscii(std::string_view a_str)
	{
		std::string result;
		result.reserve(a_str.size());
		for (char c : a_str)
			result.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
		return result;
	}

	/** @brief Case-insensitive equality for two strings. */
	inline bool IEquals(std::string_view a, std::string_view b)
	{
		return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](char ca, char cb) {
			return std::tolower(static_cast<unsigned char>(ca)) == std::tolower(static_cast<unsigned char>(cb));
		});
	}

	/**
	 * @brief Extracts the lowercased filename stem from a path, requiring a given extension.
	 *
	 * Uses std::filesystem to split the path (matching the extension+stem idiom used
	 * elsewhere in the codebase, e.g. TerrainShadows / FeatureIssues), verifies the
	 * extension case-insensitively, then lowercases the stem. Used to match asset
	 * filenames (e.g. a `.dds` texture or `.ini` config) against keyed lookup tables.
	 *
	 * @param a_path Path to a file, absolute or relative. Both `\` and `/` separators
	 *               are accepted on every platform.
	 * @param a_extension Required extension including the leading dot, e.g. ".dds" or ".ini".
	 * @return The lowercased stem, or std::nullopt when the extension doesn't match or
	 *         the stem is empty. Note std::filesystem treats a leading-dot-only name
	 *         (e.g. ".dds") as a stem with no extension, so those are rejected here too.
	 */
	inline std::optional<std::string> GetLowercaseStem(std::string_view a_path, std::string_view a_extension)
	{
		// Normalize `\` to `/` before parsing: game asset paths use backslashes, but
		// std::filesystem only treats them as separators on Windows. This keeps the
		// helper separator-agnostic on every platform (matching the hand-rolled code
		// it replaced) so the unit tests aren't Windows-only.
		std::string normalized(a_path);
		std::replace(normalized.begin(), normalized.end(), '\\', '/');
		const std::filesystem::path path = normalized;

		const std::string extension = path.extension().string();
		if (extension.size() != a_extension.size() ||
			!std::equal(extension.begin(), extension.end(), a_extension.begin(),
				[](unsigned char x, unsigned char y) { return std::tolower(x) == std::tolower(y); }))
			return std::nullopt;

		const std::string stem = path.stem().string();
		if (stem.empty())
			return std::nullopt;

		return ToLowerAscii(stem);
	}

	/** @brief Uppercases the ASCII letters in @p a_str, returning a new string. */
	inline std::string ToUpperAscii(std::string_view a_str)
	{
		std::string result;
		result.reserve(a_str.size());
		for (char c : a_str)
			result.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(c))));
		return result;
	}

	/** @brief Case-insensitive (ASCII) test that @p a_text begins with @p a_prefix. */
	inline bool IStartsWith(std::string_view a_text, std::string_view a_prefix)
	{
		return a_text.size() >= a_prefix.size() && IEquals(a_text.substr(0, a_prefix.size()), a_prefix);
	}

	/** @brief Tests that @p a_text is an http(s) address; the shell opens other text as a file or program. */
	inline bool IsWebUrl(std::string_view a_text)
	{
		return IStartsWith(a_text, "https://") || IStartsWith(a_text, "http://");
	}

	/** @brief Case-insensitive (ASCII) test that @p a_text ends with @p a_suffix. */
	inline bool IEndsWith(std::string_view a_text, std::string_view a_suffix)
	{
		return a_text.size() >= a_suffix.size() && IEquals(a_text.substr(a_text.size() - a_suffix.size()), a_suffix);
	}

	/** @brief Case-insensitive (ASCII) test that @p a_text contains @p a_needle; an empty needle is always found. */
	inline bool IContains(std::string_view a_text, std::string_view a_needle)
	{
		return std::search(a_text.begin(), a_text.end(), a_needle.begin(), a_needle.end(), [](char a, char b) {
			return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b));
		}) != a_text.end() ||
		       a_needle.empty();
	}

	/** @brief The part of @p a_text without leading and trailing ASCII whitespace (space, tab, CR, LF, FF, VT). */
	inline std::string_view TrimAscii(std::string_view a_text)
	{
		constexpr std::string_view whitespace = " \t\r\n\f\v";
		const auto first = a_text.find_first_not_of(whitespace);
		if (first == std::string_view::npos)
			return {};
		return a_text.substr(first, a_text.find_last_not_of(whitespace) - first + 1);
	}

	/** @brief Lowercases ASCII letters and turns `/` into `\\`, the form game asset paths are compared in. */
	inline std::string ToGameAssetPath(std::string_view a_path)
	{
		std::string path = ToLowerAscii(a_path);
		std::ranges::replace(path, '/', '\\');
		return path;
	}

	/** @brief Turns every `\\` in @p a_path into `/`, the key form several features store asset paths in. */
	inline std::string ToForwardSlashes(std::string a_path)
	{
		std::ranges::replace(a_path, '\\', '/');
		return a_path;
	}

	/** @brief Folder the game's model loader resolves model names under. */
	constexpr std::string_view kMeshFolder = "meshes";

	/** @brief Folder the game's texture loader resolves texture names under. */
	constexpr std::string_view kTextureFolder = "textures";

	/** @brief Extension the model loader expects. */
	constexpr std::string_view kMeshExtension = ".nif";

	/** @brief Extension the texture loader expects. */
	constexpr std::string_view kTextureExtension = ".dds";

	/** @brief Drops empty and `.` segments from a `\\`-separated path; they name no folder, so the file opened is the same. */
	inline std::string DropRedundantSegments(std::string_view a_path)
	{
		std::string result;
		result.reserve(a_path.size());
		for (std::size_t start = 0; start <= a_path.size();) {
			const auto end = std::min(a_path.find('\\', start), a_path.size());
			const auto segment = a_path.substr(start, end - start);
			if (!segment.empty() && segment != ".") {
				if (!result.empty())
					result += '\\';
				result += segment;
			}
			start = end + 1;
		}
		return result;
	}

	/** @brief Resolves @p a_path as BSResource::PrepareName does for @p a_folder, returning the rooted `\\` form; does not validate. */
	inline std::string ResolveGameAssetPath(std::string_view a_path, std::string_view a_folder)
	{
		std::string path = DropRedundantSegments(ToGameAssetPath(a_path));
		const std::string prefix = std::string(a_folder) + '\\';
		if (path.empty())
			return prefix;
		if (path.front() == a_folder.front()) {
			if (path.starts_with(prefix))
				return path;
			return prefix + path;
		}
		for (std::size_t position = 1; position + a_folder.size() < path.size(); ++position)
			if (path[position - 1] == '\\' && path.compare(position, a_folder.size(), a_folder) == 0 &&
				path[position + a_folder.size()] == '\\')
				return path.substr(position);
		return prefix + path;
	}

	/** @brief True when @p a_segment names a reserved Windows device, compared by the stem before its first dot. */
	inline bool IsWindowsDeviceName(std::string_view a_segment)
	{
		const auto stem = a_segment.substr(0, a_segment.find('.'));
		if (stem == "con" || stem == "prn" || stem == "aux" || stem == "nul")
			return true;
		return stem.size() == 4 && (stem.starts_with("com") || stem.starts_with("lpt")) && stem[3] >= '1' && stem[3] <= '9';
	}

	/** @brief True when @p a_rootedPath is a valid rooted `a_folder\\` path ending in @p a_extension, below MAX_PATH, with no control or reserved characters, dot/space-ending segments or Windows device names. */
	inline bool IsValidGameAssetPath(std::string_view a_rootedPath, std::string_view a_folder, std::string_view a_extension) noexcept
	{
		if (a_rootedPath.size() <= a_folder.size() || a_rootedPath.compare(0, a_folder.size(), a_folder) != 0 ||
			a_rootedPath[a_folder.size()] != '\\' || !a_rootedPath.ends_with(a_extension) || a_rootedPath.size() >= MAX_PATH)
			return false;
		for (const char c : a_rootedPath)
			if (static_cast<unsigned char>(c) < ' ' || std::string_view(":*?\"<>|").find(c) != std::string_view::npos)
				return false;
		const std::string_view relative = a_rootedPath.substr(a_folder.size() + 1);
		for (std::string_view rest = relative;;) {
			const auto separator = rest.find('\\');
			const auto segment = rest.substr(0, separator);
			if (!IsSinglePathComponent(segment) || segment.ends_with('.') || segment.ends_with(' ') ||
				IsWindowsDeviceName(segment))
				return false;
			if (separator == std::string_view::npos)
				break;
			rest.remove_prefix(separator + 1);
		}
		const auto lastSeparator = relative.rfind('\\');
		return relative.substr(lastSeparator == std::string_view::npos ? 0 : lastSeparator + 1) != a_extension;
	}

	/** @brief Resolves a model name the way the game's model loader does, returning the rooted `meshes\\` form. */
	inline std::string NormalizeMeshPath(std::string_view a_path)
	{
		return ResolveGameAssetPath(a_path, kMeshFolder);
	}

	/** @brief True when @p a_path is a valid rooted `meshes\\...nif` model path. */
	inline bool IsValidMeshPath(std::string_view a_path) noexcept
	{
		return IsValidGameAssetPath(a_path, kMeshFolder, kMeshExtension);
	}

	/** @brief Resolves a texture name the way the game's texture loader does, returning the rooted `textures\\` form. */
	inline std::string NormalizeTexturePath(std::string_view a_path)
	{
		return ResolveGameAssetPath(a_path, kTextureFolder);
	}

	/** @brief True when @p a_path is a valid rooted `textures\\...dds` texture path. */
	inline bool IsValidTexturePath(std::string_view a_path) noexcept
	{
		return IsValidGameAssetPath(a_path, kTextureFolder, kTextureExtension);
	}

	/** @brief Maps a normalized `textures\pbr\...` path to the same path without the `pbr\` folder. */
	inline std::string StripPbrTextureFolder(std::string a_path)
	{
		constexpr std::string_view texturePrefix = "textures\\";
		constexpr std::string_view pbrFolder = "pbr\\";
		if (a_path.starts_with(texturePrefix) && std::string_view(a_path).substr(texturePrefix.size()).starts_with(pbrFolder))
			a_path.erase(texturePrefix.size(), pbrFolder.size());
		return a_path;
	}

	/**
	 * @brief Glob match of a whole asset path: `?` is one character and `*` any run within a folder, while `**` also crosses `\\`.
	 * @note Both arguments must already be in ToGameAssetPath form.
	 */
	inline bool MatchesAssetGlob(std::string_view a_path, std::string_view a_pattern)
	{
		// reached[n]: the pattern read so far matches the first n path characters, which keeps work bounded for any pattern.
		std::vector<char> reached(a_path.size() + 1, 0);
		reached[0] = 1;
		const auto extend = [&](bool a_crossFolders) {
			for (size_t end = 1; end <= a_path.size(); ++end)
				if (reached[end - 1] && (a_crossFolders || a_path[end - 1] != '\\'))
					reached[end] = 1;
		};
		const auto consume = [&](char a_token) {
			for (size_t end = a_path.size(); end > 0; --end)
				reached[end] = reached[end - 1] && (a_token == '?' ? a_path[end - 1] != '\\' : a_path[end - 1] == a_token);
			reached[0] = 0;
		};
		while (!a_pattern.empty()) {
			if (a_pattern.starts_with("**\\")) {
				const auto noFolder = reached;
				extend(true);
				consume('\\');
				for (size_t end = 0; end <= a_path.size(); ++end)
					reached[end] |= noFolder[end];
				a_pattern.remove_prefix(3);
			} else if (a_pattern.starts_with("**")) {
				extend(true);
				a_pattern.remove_prefix(2);
			} else if (a_pattern.front() == '*') {
				extend(false);
				a_pattern.remove_prefix(1);
			} else {
				consume(a_pattern.front());
				a_pattern.remove_prefix(1);
			}
		}
		return reached.back() != 0;
	}
}
