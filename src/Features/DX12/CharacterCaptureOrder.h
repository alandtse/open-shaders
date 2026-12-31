#pragma once
#include "IlluminationCoverage.h"
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <limits>
#include <vector>

namespace DX12Native
{
	/** @brief Shared limits for the rigid list plus the NPC and player instances. */
	inline constexpr uint32_t kMaxMovers = 1536;
	inline constexpr uint32_t kMoverGroups = 2;

	/** @brief A standalone actor TLAS has identity placement and both ray roles. */
	[[nodiscard]] constexpr bool NeedsCombinedActors(bool npc, bool player, uint32_t mask, bool playerMoved)
	{
		return mask && ((npc && player) || (player && playerMoved) || ((npc || player) && mask != kMovingGeometry));
	}

	/** @brief An empty capture with rejected parts can still use the last unexpired illumination pose. */
	[[nodiscard]] constexpr bool ClearActorPose(bool illumination, bool empty, uint32_t rejected)
	{
		return empty && (!illumination || !rejected);
	}

	/** @brief Share all admitted moving solids between illumination rays while preserving standalone roles. Glass only tints light. */
	[[nodiscard]] constexpr uint32_t DynamicGeometryMask(GeometryParticipation roles, bool illumination)
	{
		if (illumination && roles)
			return roles.translucent ? kTranslucentCaster : kDynamicReceiver | kDynamicCaster;
		return (roles.receiver ? kDynamicReceiver : 0u) | (roles.caster ? kDynamicCaster : 0u);
	}

	/** @brief Moves an observation past frames where nothing was captured, so an open menu cannot expire what it hid. */
	[[nodiscard]] constexpr uint32_t ResumeObservation(uint32_t observed, uint32_t captured, uint32_t frame)
	{
		if (observed == UINT32_MAX || captured == UINT32_MAX || frame <= captured)
			return observed;
		return observed + (frame - captured - 1);
	}

	/** @brief Resume placed object discovery across active tiles without restarting at the first interior object. */
	template <class Tiles, class Visit>
	void VisitPlacedMovers(const Tiles& tiles, size_t& cursor, size_t budget, Visit visit)
	{
		size_t base = 0;
		for (const auto& tile : tiles) {
			if (!tile || !tile->placedMovers)
				continue;
			const auto& handles = *tile->placedMovers;
			while (cursor - base < handles.size()) {
				if (!budget)
					return;
				--budget;
				if (!visit(handles[cursor++ - base]))
					return;
			}
			base += handles.size();
		}
		cursor = 0;
	}

	/** @brief Sorts entries by distance and drops those beyond the limit; an entry without a usable distance comes last. */
	template <class Entry>
	void KeepNearest(std::vector<Entry>& entries, size_t limit)
	{
		for (auto& entry : entries)
			if (!std::isfinite(entry.distance))
				entry.distance = std::numeric_limits<float>::max();
		std::ranges::stable_sort(entries, {}, &Entry::distance);
		if (entries.size() > limit)
			entries.resize(limit);
	}
}
