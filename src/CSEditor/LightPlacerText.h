#pragma once

#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>

namespace LightPlacerText
{
	/** @brief Rounds a decimal literal to four places and drops its trailing zeros. */
	inline std::string RoundDecimal(const std::string& a_literal)
	{
		char buffer[64];
		std::snprintf(buffer, sizeof(buffer), "%.4f", std::strtod(a_literal.c_str(), nullptr));
		std::string text(buffer);
		text.erase(text.find_last_not_of('0') + 1);
		if (text.back() == '.')
			text.pop_back();
		return text;
	}

	/**
	 * @brief Rounds the decimals of an indented JSON dump and puts each whiteList and blackList on one line.
	 * @details String contents are copied unchanged, since plugin names and model paths can hold brackets and decimals.
	 */
	inline std::string Compact(std::string_view a_json)
	{
		std::string result;
		result.reserve(a_json.size());
		const auto isDigit = [&](size_t a_index) { return a_index < a_json.size() && std::isdigit(static_cast<unsigned char>(a_json[a_index])); };
		const auto isSpace = [&](size_t a_index) { return a_index < a_json.size() && std::isspace(static_cast<unsigned char>(a_json[a_index])); };

		bool inFilterList = false;
		for (size_t i = 0; i < a_json.size();) {
			const char c = a_json[i];
			if (c == '"') {
				size_t end = i + 1;
				while (end < a_json.size() && a_json[end] != '"')
					end += a_json[end] == '\\' ? 2 : 1;
				const auto token = a_json.substr(i, end + 1 - i);
				result += token;
				i += token.size();
				if ((token == R"("whiteList")" || token == R"("blackList")") && a_json.substr(i).starts_with(": [")) {
					result += ": [";
					i += 3;
					inFilterList = true;
				}
			} else if (isDigit(i)) {
				size_t end = i;
				while (isDigit(end))
					++end;
				if (end + 1 < a_json.size() && a_json[end] == '.' && isDigit(end + 1)) {
					++end;
					while (isDigit(end))
						++end;
					result += RoundDecimal(std::string(a_json.substr(i, end - i)));
				} else {
					result += a_json.substr(i, end - i);
				}
				i = end;
				if (i < a_json.size() && (a_json[i] == 'e' || a_json[i] == 'E')) {
					do
						result += a_json[i++];
					while (isDigit(i) || (i < a_json.size() && (a_json[i] == '-' || a_json[i] == '+')));
				}
			} else if (inFilterList && isSpace(i)) {
				++i;
			} else {
				result += c;
				++i;
				if (inFilterList && c == ',')
					result += ' ';
				else if (c == ']')
					inFilterList = false;
			}
		}
		return result;
	}
}
