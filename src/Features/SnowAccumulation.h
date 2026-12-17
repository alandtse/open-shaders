#pragma once

#include <nlohmann/json.hpp>

namespace SnowTransport
{
	/** Player choices for wind-driven snow. Older profiles use the tested defaults. */
	struct Options
	{
		bool snowbanks{ true };
		bool groundDrift{ true };
		bool spindrift{ true };

		/** Ground samples are needed even when only the snowbank solver is active. */
		[[nodiscard]] constexpr bool NeedsGround() const noexcept { return snowbanks || groundDrift; }

		/** Load only player preferences. Developer overrides never enter a profile. */
		static Options Load(const nlohmann::json& a_json)
		{
			Options options;
			const auto readSwitch = [&](const char* key, bool& value) {
				const auto it = a_json.find(key);
				if (it != a_json.end() && it->is_boolean())
					value = it->get<bool>();
			};
			readSwitch("Snowbanks", options.snowbanks);
			readSwitch("GroundDrift", options.groundDrift);
			readSwitch("Spindrift", options.spindrift);
			return options;
		}

		/** Return the Physical Snow accumulation block. */
		[[nodiscard]] nlohmann::json Save() const
		{
			return { { "Snowbanks", snowbanks }, { "GroundDrift", groundDrift }, { "Spindrift", spindrift } };
		}
	};
}
