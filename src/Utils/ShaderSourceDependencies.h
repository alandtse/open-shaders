#pragma once

#include "ContentHash.h"
#include "StringUtils.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace SIE
{
	struct IncludeParseEntry
	{
		std::chrono::system_clock::time_point selfMTime;
		std::vector<std::filesystem::path> includes;
		std::optional<Util::ContentHash::Hash128> selfContentHash;
	};

	struct ShaderIncludeParseCache
	{
		std::unordered_map<std::string, IncludeParseEntry> entries;
		std::mutex mutex;
	};

	class ShaderSourceDependencies
	{
	public:
		/** @brief Keep dependency discovery and content hashing on the same include graph. */
		std::shared_ptr<ShaderIncludeParseCache> Snapshot() const { return current.load(); }

		/** @brief Recheck include paths because an unchanged parent can now resolve a new file. */
		void IncludeAdded()
		{
			current.store(std::make_shared<ShaderIncludeParseCache>());
		}

	private:
		std::atomic<std::shared_ptr<ShaderIncludeParseCache>> current{ std::make_shared<ShaderIncludeParseCache>() };
	};

	inline std::string NormalizedPathKey(const std::filesystem::path& path)
	{
		// lexically_normal collapses ".."/"." spellings so aliases of one file share a key
		// (and can't slip past the per-call cycle guard).
		std::string key = Util::PathToUtf8(path.lexically_normal());
#ifdef _WIN32
		std::transform(key.begin(), key.end(), key.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
#endif
		return key;
	}

	// Folds a_path's key + mtime into *a_fingerprint once per node's first visit,
	// so it also changes on a closure shape change, unlike max mtime alone.
	inline void FoldClosureFingerprint(Util::ContentHash::Hash128* a_fingerprint, const std::string& a_key,
		std::chrono::system_clock::time_point a_mtime)
	{
		if (!a_fingerprint)
			return;
		const int64_t ticks = a_mtime.time_since_epoch().count();
		*a_fingerprint = Util::ContentHash::CombineHashes(*a_fingerprint,
			Util::ContentHash::CombineHashes(Util::ContentHash::HashString(a_key), Util::ContentHash::HashBytes(&ticks, sizeof(ticks))));
	}

	/// Newest mtime across a shader source and its recursive quoted includes. Only the parsed
	/// include lists are cached across calls by file mtime within each snapshot; every query re-stats
	/// the graph, so a changed descendant is always seen. The scan is textual (preprocessor-blind),
	/// which over-approximates: an ifdef'd-out include still contributes its mtime. That errs
	/// toward recompiling, never toward serving stale.
	inline std::chrono::system_clock::time_point GetMaxShaderMTimeInternal(
		const std::filesystem::path& path,
		const std::filesystem::path& shadersRoot,
		ShaderIncludeParseCache& parseCache,
		std::unordered_map<std::string, std::chrono::system_clock::time_point>& callResults,
		Util::ContentHash::Hash128* fingerprint = nullptr, bool* complete = nullptr)
	{
		const std::string key = NormalizedPathKey(path);
		if (auto it = callResults.find(key); it != callResults.end())
			return it->second;
		// In-progress marker: an include cycle resolves to min() and drops out of the max.
		callResults[key] = std::chrono::system_clock::time_point::min();

		std::error_code ec;
		const auto selfMTime = std::chrono::clock_cast<std::chrono::system_clock>(std::filesystem::last_write_time(path, ec));
		if (ec) {
			if (complete)
				*complete = false;
			// Unreadable source: report "just changed" so the cache recompiles rather than serving stale.
			const auto now = std::chrono::system_clock::now();
			callResults[key] = now;
			// now() never repeats, so a closure containing this node never re-hits
			// the digest memo below -- conservatively forces a recompile.
			FoldClosureFingerprint(fingerprint, key, now);
			return now;
		}
		FoldClosureFingerprint(fingerprint, key, selfMTime);

		// Hold the cache mutex only around the shared-map lookup/insert; the stat above and the
		// file read below run unlocked so parallel validity checks don't serialize on cold boot.
		// The include list is copied out (never a pointer into the map) so a concurrent insert
		// can't rehash it out from under the recursion.
		std::vector<std::filesystem::path> includes;
		bool cached = false;
		{
			std::lock_guard lock(parseCache.mutex);
			if (auto it = parseCache.entries.find(key); it != parseCache.entries.end() && it->second.selfMTime == selfMTime) {
				includes = it->second.includes;
				cached = true;
			}
		}

		if (!cached) {
			std::ifstream ifs(path);
			if (!ifs.is_open()) {
				if (complete)
					*complete = false;
				const auto now = std::chrono::system_clock::now();
				FoldClosureFingerprint(fingerprint, key, now);
				callResults[key] = now;
				return now;
			}
			std::string line;
			while (std::getline(ifs, line)) {
				// Accept whitespace between '#' and "include" ("#	include" is the norm in
				// this repo's nested-#if style).
				size_t pos = line.find_first_not_of(" 	");
				if (pos == std::string::npos || line[pos] != '#')
					continue;
				pos = line.find_first_not_of(" 	", pos + 1);
				if (pos == std::string::npos || line.compare(pos, 7, "include") != 0)
					continue;
				// Accept both quoted and angle-bracket includes; under-tracking either
				// form risks serving a stale cache, which the textual scan must never do.
				const size_t afterInclude = pos + 7;
				const size_t firstDelim = line.find_first_of("\"<", afterInclude);
				if (firstDelim == std::string::npos)
					continue;
				const char closeDelim = line[firstDelim] == '"' ? '"' : '>';
				const size_t secondDelim = line.find(closeDelim, firstDelim + 1);
				if (secondDelim == std::string::npos || secondDelim == firstDelim + 1)
					continue;
				const std::string includeName = line.substr(firstDelim + 1, secondDelim - firstDelim - 1);

				std::error_code rootEc, parentEc;
				std::filesystem::path includePath = shadersRoot / includeName;
				if (!std::filesystem::exists(includePath, rootEc)) {
					includePath = path.parent_path() / includeName;
					// Clean "not found" at both probes: an ifdef'd-out include for an uninstalled
					// feature. Skipping matches the compiler (which never opens it). A probe IO error
					// instead falls through so the stat below forces a recompile rather than serving stale.
					if (!std::filesystem::exists(includePath, parentEc) && !rootEc && !parentEc)
						continue;
				}
				includes.push_back(std::move(includePath));
			}
			if (ifs.bad() || !ifs.eof()) {
				if (complete)
					*complete = false;
				const auto now = std::chrono::system_clock::now();
				FoldClosureFingerprint(fingerprint, key, now);
				callResults[key] = now;
				return now;
			}
			std::lock_guard lock(parseCache.mutex);
			parseCache.entries[key] = IncludeParseEntry{ selfMTime, includes, std::nullopt };
		}

		auto maxTime = selfMTime;
		for (const auto& includePath : includes)
			maxTime = std::max(maxTime, GetMaxShaderMTimeInternal(includePath, shadersRoot, parseCache, callResults, fingerprint, complete));

		callResults[key] = maxTime;
		return maxTime;
	}
}
