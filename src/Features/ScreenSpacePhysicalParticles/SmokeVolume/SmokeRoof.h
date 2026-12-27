#pragma once

#include "Utils/Hash.h"
#include "Utils/MathUtils.h"

#include <algorithm>
#include <ankerl/unordered_dense.h>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <limits>
#include <numbers>
#include <utility>

/** @brief How smoke gathers and spreads below a roof; free of engine calls so it can be tested alone. */
namespace ScreenSpacePhysicalParticles::Smoke
{
	/** @brief Ceiling height where nothing is overhead. */
	inline constexpr float kNoRoof = std::numeric_limits<float>::max();
	/** @brief Puff radii kept between a puff's centre and the ceiling that holds it back. */
	inline constexpr float kRoofGapRadii = 0.6F;
	/** @brief Puff radii below a ceiling from which it no longer cuts into the puff. */
	inline constexpr float kRoofReachRadii = 1.5F;
	/** @brief Units per second by which the ceiling a puff sees may move, so a beam or roof edge never changes the smoke at once. */
	inline constexpr float kRoofShiftSpeed = 200.0F;
	/** @brief Units a ceiling may drop from one column to the next before it holds smoke back like a wall. */
	inline constexpr float kRoofDip = 8.0F;
	/** @brief Units of sliding along a roof that widen a puff by its own radius, and the widest it gets. */
	inline constexpr float kRoofSpreadDistance = 150.0F;
	inline constexpr float kMaximumRoofGrowth = 1.8F;

	/** @brief Ceilings and walls around one fire, looked up once per column and then refreshed one column at a time. */
	class RoofMap
	{
	public:
		static constexpr float kColumnWidth = 24.0F;
		static constexpr std::size_t kMaximumColumns = 1024;

		/**
		 * @brief Ceiling above the column that holds a point.
		 * @param a_find Called with the centre of an unknown column; returns its ceiling height or kNoRoof.
		 */
		template <class Find>
		[[nodiscard]] float Ceiling(float a_x, float a_y, Find&& a_find)
		{
			return Lookup({ Index(a_x), Index(a_y) }, a_find).ceiling;
		}

		/**
		 * @brief Whether a wall stands between two neighbouring columns.
		 * @param a_blocked Called with the centres of both columns at the smoke's height when their border is unknown.
		 */
		template <class Find, class Blocked>
		[[nodiscard]] bool HasWall(const float3& a_from, const float3& a_to, Find&& a_find, Blocked&& a_blocked)
		{
			const Key from{ Index(a_from.x), Index(a_from.y) };
			const Key to{ Index(a_to.x), Index(a_to.y) };
			if (from == to)
				return false;
			const auto side = static_cast<std::uint32_t>(3 * (std::clamp(to.second - from.second, -1, 1) + 1) + std::clamp(to.first - from.first, -1, 1) + 1);
			auto& column = Lookup(from, a_find);
			const auto bit = static_cast<std::uint16_t>(1U << side);
			if (!(column.knownSides & bit)) {
				column.knownSides |= bit;
				if (a_blocked(float3(Center(from.first), Center(from.second), a_from.z), float3(Center(to.first), Center(to.second), a_from.z)))
					column.walls |= bit;
			}
			return (column.walls & bit) != 0;
		}

		/** @brief Looks one known column up again, so roofs, doors and walls that load or move later are noticed. */
		template <class Find>
		void RefreshNext(Find&& a_find)
		{
			if (columns.empty())
				return;
			next = (next + 1) % columns.size();
			const auto entry = std::next(columns.begin(), static_cast<std::ptrdiff_t>(next));
			entry->second = { a_find(Center(entry->first.first), Center(entry->first.second)) };
		}

		[[nodiscard]] std::size_t Columns() const noexcept { return columns.size(); }
		/** @brief Lowest known ceiling; kNoRoof when nothing is overhead. */
		[[nodiscard]] float Lowest() const
		{
			float lowest = kNoRoof;
			for (const auto& [key, column] : columns)
				lowest = std::min(lowest, column.ceiling);
			return lowest;
		}

	private:
		using Key = std::pair<std::int32_t, std::int32_t>;
		struct Column
		{
			float ceiling{ kNoRoof };
			std::uint16_t knownSides{};  // one bit per neighbour
			std::uint16_t walls{};
		};
		[[nodiscard]] static std::int32_t Index(float a_position) { return static_cast<std::int32_t>(std::floor(a_position / kColumnWidth)); }
		[[nodiscard]] static float Center(std::int32_t a_index) { return (static_cast<float>(a_index) + 0.5F) * kColumnWidth; }

		template <class Find>
		[[nodiscard]] Column& Lookup(const Key& a_key, Find&& a_find)
		{
			if (const auto known = columns.find(a_key); known != columns.end())
				return known->second;
			if (columns.size() >= kMaximumColumns)
				columns.clear();
			return columns.emplace(a_key, Column{ a_find(Center(a_key.first), Center(a_key.second)) }).first->second;
		}

		ankerl::unordered_dense::map<Key, Column> columns;
		std::size_t next{};
	};

	/** @brief One puff as the game places it. */
	struct RoofPuff
	{
		float seed{};  // identifies the puff
		float age{};
		float3 center{};
		float radius{};
	};

	/** @brief Where a puff really is, given the roofs and walls it has met. */
	struct RoofTrack
	{
		float seed{};
		float age{};
		float3 source{};  // the game's place for it
		float3 center{};
		float heading{};           // radians, the way it slides along a roof
		float slid{};              // units travelled along roofs
		float ceiling{ kNoRoof };  // eased height at which it is cut off
		float visibility{ 1.0F };  // for smoke caught inside or above a roof
		bool covered{};
		bool aboveRoof{};  // blown over a roof from open air, so that roof does not hold it back

		/** @brief How much wider than the game's puff it has become. */
		[[nodiscard]] float Growth() const { return std::min(1.0F + slid / kRoofSpreadDistance, kMaximumRoofGrowth); }
	};

	namespace Detail
	{
		/** @brief Whether smoke may drift from one place to the next: not through walls, nor under a much lower part of its roof. */
		template <class Room>
		[[nodiscard]] bool CanDrift(const RoofTrack& a_track, const float3& a_to, float a_gap, Room& a_room)
		{
			if (a_track.covered && a_room.Ceiling(a_to.x, a_to.y) - a_gap < a_track.center.z - kRoofDip)
				return false;
			return !a_room.HasWall(a_track.center, a_to);
		}

		/** @brief Notes whether the puff's present column has a roof that holds it back. */
		template <class Room>
		[[nodiscard]] float Settle(RoofTrack& a_track, Room& a_room)
		{
			const float ceiling = a_room.Ceiling(a_track.center.x, a_track.center.y);
			const bool hasRoof = ceiling < kNoRoof;
			if (!hasRoof || a_track.center.z < ceiling)
				a_track.aboveRoof = false;
			else if (!a_track.covered)
				a_track.aboveRoof = true;
			a_track.covered = hasRoof && !a_track.aboveRoof;
			return ceiling;
		}

		/** @brief Moves a puff by one short step; rise that a roof stops becomes sliding along it. */
		template <class Room>
		void Step(RoofTrack& a_track, const float3& a_move, float a_gap, float a_maximumDrop, Room& a_room)
		{
			const float limit = a_track.covered ? a_room.Ceiling(a_track.center.x, a_track.center.y) - a_gap : kNoRoof;
			const float wanted = a_track.center.z + a_move.z;
			const float reached = std::min(wanted, std::max(limit, a_track.center.z - a_maximumDrop));
			const float slide = std::max(wanted - std::max(reached, a_track.center.z), 0.0F);
			a_track.center.z = reached;

			// The free drift is tried first, then the slide alone, turned ever further from its heading.
			constexpr float kTurn = std::numbers::pi_v<float> / 4.0F;
			constexpr std::array<float, 8> kTurns{ 0.0F, kTurn, -kTurn, 2.0F * kTurn, -2.0F * kTurn, 3.0F * kTurn, -3.0F * kTurn, 4.0F * kTurn };
			const auto slideAlong = [&](float a_heading) { return float3(slide * std::cos(a_heading), slide * std::sin(a_heading), 0.0F); };
			const float3 drifted = a_track.center + float3(a_move.x, a_move.y, 0.0F) + slideAlong(a_track.heading);
			if (CanDrift(a_track, drifted, a_gap, a_room)) {
				a_track.center = drifted;
				a_track.slid += slide;
			} else if (slide > 0.0F) {
				for (const float turn : kTurns) {
					const float3 turned = a_track.center + slideAlong(a_track.heading + turn);
					if (CanDrift(a_track, turned, a_gap, a_room)) {
						a_track.center = turned;
						a_track.heading += turn;
						a_track.slid += slide;
						break;
					}
				}
			}
			(void)Settle(a_track, a_room);
		}
	}

	/**
	 * @brief Carries a puff along the game's movement, held back by roofs and walls.
	 * @param a_previous The puff's last track, or null for a new puff.
	 * @param a_fire Position of the fire the smoke comes from.
	 * @param a_room Answers Ceiling(x, y) and HasWall(from, to).
	 */
	template <class Room>
	[[nodiscard]] RoofTrack AdvanceRoof(const RoofTrack* a_previous, const RoofPuff& a_puff, const float3& a_fire, Room&& a_room)
	{
		constexpr float kStep = 0.5F * RoofMap::kColumnWidth;
		constexpr float kMaximumSteps = 64.0F;
		const float gap = kRoofGapRadii * a_puff.radius;

		RoofTrack track;
		float maximumDrop = kNoRoof;
		if (a_previous) {
			track = *a_previous;
			maximumDrop = kRoofShiftSpeed * std::max(a_puff.age - a_previous->age, 0.0F);
		} else {
			// Smoke first seen under a roof retraces its way from the fire; in the open it is simply where the game has it.
			track.heading = 2.0F * std::numbers::pi_v<float> * Util::Random01(std::bit_cast<std::uint32_t>(a_puff.seed));
			const bool fireCovered = a_room.Ceiling(a_fire.x, a_fire.y) < kNoRoof;
			track.covered = fireCovered;
			track.source = track.center = fireCovered ? a_fire : a_puff.center;
			(void)Detail::Settle(track, a_room);
		}

		const float3 move = a_puff.center - track.source;
		const float steps = std::clamp(std::ceil((std::hypot(move.x, move.y) + std::abs(move.z)) / kStep), 1.0F, kMaximumSteps);
		for (float step = 0.0F; step < steps; step += 1.0F)
			Detail::Step(track, move / steps, gap, maximumDrop / steps, a_room);

		// Higher ceilings than this leave the puff whole, so easing starts from here.
		const float openCeiling = track.center.z + kRoofReachRadii * a_puff.radius * track.Growth();
		const float target = track.covered ? std::min(a_room.Ceiling(track.center.x, track.center.y), openCeiling) : openCeiling;
		if (a_previous) {
			const float current = std::min(a_previous->ceiling, openCeiling);
			track.ceiling = current + std::clamp(target - current, -maximumDrop, maximumDrop);
		} else {
			track.ceiling = target;
		}
		track.visibility = Util::Smoothstep(0.0F, gap, track.ceiling - track.center.z);
		track.seed = a_puff.seed;
		track.age = a_puff.age;
		track.source = a_puff.center;
		return track;
	}
}
