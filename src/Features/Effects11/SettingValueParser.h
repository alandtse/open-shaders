#pragma once

#include <cctype>
#include <cmath>
#include <string>

namespace Effects11Settings
{
	/** @brief Parses a finite float with optional surrounding whitespace, preserving the output on failure. */
	inline bool TryParseFloat(const std::string& a_value, float& a_out)
	{
		if (a_value.empty())
			return false;
		try {
			size_t pos;
			const float parsed = std::stof(a_value, &pos);
			for (size_t i = pos; i < a_value.size(); ++i) {
				if (!std::isspace(static_cast<unsigned char>(a_value[i]))) {
					return false;
				}
			}
			// stof accepts "nan"/"inf", and std::clamp lets NaN through
			if (!std::isfinite(parsed))
				return false;
			a_out = parsed;
			return true;
		} catch (...) {
			return false;
		}
	}

	/** @brief Like TryParseFloat, but also accepts an HLSL float literal suffix such as "0.5f". */
	inline bool TryParseHlslFloat(const std::string& a_value, float& a_out)
	{
		if (TryParseFloat(a_value, a_out))
			return true;
		const auto last = a_value.find_last_not_of(" \t\r\n");
		if (last == std::string::npos || last == 0 || (a_value[last] != 'f' && a_value[last] != 'F'))
			return false;
		return TryParseFloat(a_value.substr(0, last), a_out);
	}

	/** @brief Writes a whole number such as "2" as "2.0", which HLSL would otherwise divide as an integer; other text is unchanged. */
	inline std::string ToHlslFloatLiteral(std::string a_value)
	{
		float parsed;
		if (TryParseFloat(a_value, parsed) && a_value.find_first_not_of("+-0123456789") == std::string::npos)
			a_value += ".0";
		return a_value;
	}
}
