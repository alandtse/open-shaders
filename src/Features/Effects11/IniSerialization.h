#pragma once

#include "Utils/StringUtils.h"

#include <format>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace Effects11Util::Ini
{
	/** @brief Formats a float with the shortest round-trippable representation. */
	inline std::string FormatFloat(float value)
	{
		return std::format("{}", value);
	}

	/** @brief Formats a span of floats as a comma-separated INI value. */
	inline std::string FormatFloatList(std::span<const float> values)
	{
		std::string result;
		for (size_t i = 0; i < values.size(); ++i) {
			if (i > 0)
				result += ", ";
			result += FormatFloat(values[i]);
		}
		return result;
	}

	/** @brief Finds the values GetPrivateProfileString finds, but opens the file once per section instead of once per key. */
	class SectionReader
	{
	public:
		explicit SectionReader(std::string a_path) :
			path(std::move(a_path)) {}

		/** @return The value without its quotes, or null when the key is missing or empty. */
		const std::string* Find(const std::string& a_section, std::string_view a_key)
		{
			const auto* value = Lookup(a_section, a_key);
			return value && !value->empty() ? value : nullptr;
		}

		/** @return True when the file has the key, even with an empty value. */
		bool Contains(const std::string& a_section, std::string_view a_key) { return Lookup(a_section, a_key) != nullptr; }

	private:
		using Values = std::unordered_map<std::string, std::string>;
		static constexpr size_t kInitialSectionSize = 32768;

		const std::string* Lookup(const std::string& a_section, std::string_view a_key)
		{
			const auto [section, added] = sections.try_emplace(a_section);
			if (added)
				ReadSection(a_section, section->second);
			const auto value = section->second.find(Util::ToLowerAscii(Util::TrimAscii(a_key)));
			return value != section->second.end() ? &value->second : nullptr;
		}

		void ReadSection(const std::string& a_section, Values& a_values) const
		{
			std::vector<char> buffer(kInitialSectionSize);
			// A full buffer returns its size less the two closing nulls.
			while (GetPrivateProfileSectionA(a_section.c_str(), buffer.data(), static_cast<DWORD>(buffer.size()), path.c_str()) == buffer.size() - 2)
				buffer.assign(buffer.size() * 2, '\0');

			for (std::string_view line = buffer.data(); !line.empty(); line = line.data() + line.size() + 1) {
				const auto split = line.find('=');
				if (split == std::string_view::npos)
					continue;
				auto value = Util::TrimAscii(line.substr(split + 1));
				if (value.size() >= 2 && value.front() == value.back() && (value.front() == '"' || value.front() == '\''))
					value = value.substr(1, value.size() - 2);
				a_values.try_emplace(Util::ToLowerAscii(Util::TrimAscii(line.substr(0, split))), value);
			}
		}

		std::string path;
		std::unordered_map<std::string, Values> sections;
	};
}
