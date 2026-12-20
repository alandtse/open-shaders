#include "WeatherIDParser.h"

#include <algorithm>
#include <charconv>
#include <sstream>
#include <stdexcept>
#include <string_view>

namespace WeatherIDParser
{
	uint32_t ParseHexID(const std::string& hexStr)
	{
		constexpr auto whitespace = " \t\r\n\f\v";
		const auto first = hexStr.find_first_not_of(whitespace);
		if (first == std::string::npos)
			return 0;

		std::string_view token(hexStr.data() + first, hexStr.find_last_not_of(whitespace) - first + 1);
		if (token.starts_with("0x") || token.starts_with("0X"))
			token.remove_prefix(2);

		uint32_t id = 0;
		const auto end = token.data() + token.size();
		const auto result = std::from_chars(token.data(), end, id, 16);
		if (result.ec != std::errc() || result.ptr != end)
			throw std::invalid_argument("Invalid hexadecimal form ID");

		return id;
	}

	Result Parse(const std::string& weatherIDsStr)
	{
		Result result;

		// ENB weatherlist.ini uses commas or whitespace to separate IDs; normalize to whitespace.
		std::string normalized = weatherIDsStr;
		std::replace(normalized.begin(), normalized.end(), ',', ' ');

		std::stringstream ss(normalized);
		std::string token;

		while (ss >> token) {
			try {
				uint32_t weatherID = ParseHexID(token);
				if (weatherID != 0) {
					result.weatherIDs.push_back(weatherID);
				}
			} catch (const std::exception& e) {
				result.invalidTokens.emplace_back(token, e.what());
			}
		}

		return result;
	}
}
