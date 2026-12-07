#pragma once

#include <algorithm>
#include <cmath>

namespace DX12Native
{
	inline constexpr float kOverdriveStaticShadowReach = 2.0f;

	struct ShadowExecutionPolicy
	{
		bool authoredOnly;
		float staticReach;
		float dynamicReach;
		float proximityScale;

		constexpr bool AcceptsSource(bool authored) const { return !authoredOnly || authored; }
		constexpr bool Admit(bool authored, bool spatiallyRelevant, bool dynamicallyRelevant) const
		{
			return AcceptsSource(authored) && (spatiallyRelevant || dynamicallyRelevant);
		}
	};

	constexpr ShadowExecutionPolicy ExecutionPolicy(bool overdrive)
	{
		const float reach = overdrive ? kOverdriveStaticShadowReach : 1.0f;
		return { !overdrive, reach, reach, 1.0f };
	}

	constexpr float StaticShadowReach(bool overdrive) { return ExecutionPolicy(overdrive).staticReach; }

	// The same stabilized illumination radius governs entry and exit, independently of shadow reach.
	inline bool ProximityShadowEligible(double distanceSquared, double radius, const ShadowExecutionPolicy& policy)
	{
		if (!std::isfinite(distanceSquared) || distanceSquared < 0.0 || !std::isfinite(radius) || radius <= 0.0)
			return false;
		const double boundary = radius * policy.proximityScale;
		return distanceSquared <= boundary * boundary;
	}

	// Test influence overlap, not just the cell containing the emitter's origin.
	inline bool ShadowInfluenceIntersectsTile(double x, double y, double radius, double tileX, double tileY, double size)
	{
		if (!(size > 0.0) || !(radius > 0.0) || !std::isfinite(x) || !std::isfinite(y) || !std::isfinite(radius))
			return false;
		const double left = tileX * size, bottom = tileY * size;
		const double dx = x - std::clamp(x, left, left + size);
		const double dy = y - std::clamp(y, bottom, bottom + size);
		return dx * dx + dy * dy <= radius * radius;
	}

	static_assert(ExecutionPolicy(false).authoredOnly);
	static_assert(!ExecutionPolicy(true).authoredOnly);
	static_assert(ExecutionPolicy(false).staticReach == 1.0f && ExecutionPolicy(false).dynamicReach == 1.0f);
	static_assert(ExecutionPolicy(true).staticReach == 2.0f && ExecutionPolicy(true).dynamicReach == 2.0f);
}
