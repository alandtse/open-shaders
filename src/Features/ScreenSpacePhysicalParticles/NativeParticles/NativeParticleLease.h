#pragma once

#include <algorithm>
#include <cstdint>

namespace ScreenSpacePhysicalParticles::Native
{
	struct Lease
	{
		std::uint32_t pins{};
		double retireAfter{};

		void Pin() { ++pins; }

		void Submit(double now, float remaining)
		{
			--pins;
			retireAfter = std::max(retireAfter, now + static_cast<double>(remaining) + 0.25);
		}

		bool Reusable(double now) const { return pins == 0 && now > retireAfter; }
	};
}
