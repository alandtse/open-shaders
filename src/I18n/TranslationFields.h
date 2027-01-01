#pragma once

#include <algorithm>
#include <string_view>
#include <vector>

namespace I18nFields
{
	/** @brief The replacement fields of a text, as std::format and I18n::Format read them. */
	struct Fields
	{
		std::vector<std::string_view> automatic;  ///< "{}" and "{:spec}", in order
		std::vector<std::string_view> named;      ///< "{name}" and "{0}"
		bool paired = true;                       ///< Every brace has its partner
		bool doubled = false;                     ///< Has "{{" or "}}", which only std::format turns into one brace
	};

	inline Fields Parse(std::string_view text)
	{
		Fields fields;
		for (size_t i = 0; i < text.size(); ++i) {
			if (text[i] != '{' && text[i] != '}')
				continue;
			if (i + 1 < text.size() && text[i + 1] == text[i]) {
				fields.doubled = true;
				++i;
				continue;
			}
			const auto close = text[i] == '{' ? text.find('}', i) : std::string_view::npos;
			if (close == std::string_view::npos) {
				fields.paired = false;
				continue;
			}
			const auto inside = text.substr(i + 1, close - i - 1);
			(inside.empty() || inside.front() == ':' ? fields.automatic : fields.named).push_back(inside);
			i = close;
		}
		return fields;
	}

	/** @brief Whether a translation reads only fields the English text passes; std::vformat throws on any other. */
	inline bool ReadsOnlyEnglish(std::string_view translation, std::string_view english)
	{
		const auto read = Parse(translation);
		const auto passed = Parse(english);
		const bool isFormat = !passed.automatic.empty() || !passed.named.empty();
		return (read.paired || !passed.paired || !isFormat) &&
		       (!read.doubled || passed.doubled || !passed.automatic.empty()) &&
		       read.automatic.size() <= passed.automatic.size() &&
		       std::equal(read.automatic.begin(), read.automatic.end(), passed.automatic.begin()) &&
		       std::ranges::all_of(read.named, [&](const auto field) { return std::ranges::find(passed.named, field) != passed.named.end(); });
	}
}
