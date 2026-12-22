#pragma once

#include <algorithm>
#include <cmath>
#include <nlohmann/json.hpp>

namespace SnowTransport
{
	/** Player choices for wind-driven snow. Older profiles use the tested defaults. */
	struct Options
	{
		bool snowbanks{ true };
		bool groundDrift{ true };
		bool spindrift{ true };
		static constexpr float minSpeed = 1.0f;
		static constexpr float maxSpeed = 4.0f;
		float simulationSpeed{ minSpeed };

		/** Ground samples are needed even when only the snowbank solver is active. */
		[[nodiscard]] constexpr bool NeedsGround() const noexcept { return snowbanks || groundDrift; }

		/** Use normal speed for old profiles or invalid values. */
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
			const auto speed = a_json.find("SimulationSpeed");
			if (speed != a_json.end() && speed->is_number()) {
				const auto value = speed->get<double>();
				if (std::isfinite(value))
					options.simulationSpeed = static_cast<float>(std::clamp(value, double(minSpeed), double(maxSpeed)));
			}
			return options;
		}

		/** Return the Physical Snow accumulation block. */
		[[nodiscard]] nlohmann::json Save() const
		{
			return { { "Snowbanks", snowbanks }, { "GroundDrift", groundDrift }, { "Spindrift", spindrift }, { "SimulationSpeed", simulationSpeed } };
		}
	};
}
