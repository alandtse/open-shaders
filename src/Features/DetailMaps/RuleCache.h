#pragma once

#include "Utils/StringUtils.h"

#include <ankerl/unordered_dense.h>

#include <algorithm>
#include <cstdint>

namespace DetailMapsRules
{
	constexpr int32_t NoMatch = -1;

	/**
	 * @brief Per-texture memo of the Detail Maps rule a draw resolves to, so rule globs run once per texture and texture set.
	 * @tparam Texture The diffuse texture type the cache is keyed by.
	 * @tparam Set The texture set type whose diffuse path is the fallback match.
	 * @tparam Name The texture name type, compared to detect a texture reused under a new name.
	 */
	template <class Texture, class Set, class Name>
	class RuleCache
	{
	public:
		static constexpr size_t MaxEntries = 8192;

		/**
		 * @brief The rule for @p a_texture, falling back to its texture set's diffuse path only when the name matches no rule.
		 * @param a_setPath The set's diffuse path; its pointer identifies the path, as engine paths are interned.
		 * @param a_match Returns the rule index for a texture path, or a negative value for no rule.
		 */
		template <class Match>
		int32_t Find(Texture* a_texture, const Name& a_name, const Set* a_set, const char* a_setPath, Match&& a_match)
		{
			if (a_texture == lastTexture && a_set == lastSet)
				return lastRule;

			auto it = entries.find(a_texture);
			if (it == entries.end() || it->second.name != a_name) {
				if (entries.size() >= MaxEntries)
					entries.clear();
				it = entries.insert_or_assign(a_texture, Entry{ a_name, std::max(a_match(a_name.c_str()), NoMatch) }).first;
			}

			int32_t rule = it->second.rule;
			if (rule == NoMatch && a_set && a_setPath && *a_setPath)
				rule = FindSetRule(a_set, a_setPath, a_name, a_match);

			lastTexture = a_texture;
			lastSet = a_set;
			lastRule = rule;
			return lastRule;
		}

		/** @brief Drops the last-draw shortcut, keeping the per-texture entries. */
		void ForgetLast()
		{
			lastTexture = nullptr;
			lastSet = nullptr;
			lastRule = NoMatch;
		}

		/** @brief Drops every cached rule. */
		void Clear()
		{
			entries.clear();
			setEntries.clear();
			ForgetLast();
		}

		/** @brief Whether no rule is cached. */
		bool Empty() const { return entries.empty() && setEntries.empty(); }

	private:
		struct Entry
		{
			Name name;
			int32_t rule = NoMatch;
		};

		struct SetEntry
		{
			const char* path = nullptr;
			int32_t rule = NoMatch;
		};

		template <class Match>
		int32_t FindSetRule(const Set* a_set, const char* a_setPath, const Name& a_name, Match& a_match)
		{
			auto it = setEntries.find(a_set);
			if (it == setEntries.end() || it->second.path != a_setPath) {
				const bool sameAsName = Util::NormalizeTexturePath(a_setPath) == Util::NormalizeTexturePath(a_name.c_str());
				if (setEntries.size() >= MaxEntries)
					setEntries.clear();
				it = setEntries.insert_or_assign(a_set, SetEntry{ a_setPath, sameAsName ? NoMatch : std::max(a_match(a_setPath), NoMatch) }).first;
			}
			return it->second.rule;
		}

		ankerl::unordered_dense::map<Texture*, Entry> entries;
		ankerl::unordered_dense::map<const Set*, SetEntry> setEntries;
		Texture* lastTexture = nullptr;
		const Set* lastSet = nullptr;
		int32_t lastRule = NoMatch;
	};
}
