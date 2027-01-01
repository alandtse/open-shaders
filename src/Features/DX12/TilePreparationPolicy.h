#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>

namespace DX12
{
	/** @brief Maximum preparation worker restart attempts. */
	inline constexpr uint32_t kMaxPreparationWorkerRestarts = 3;

	/** @brief Reports whether a worker can accept another outstanding request. */
	constexpr bool PreparationWorkerAcceptsRequest(unsigned capacity, std::size_t outstanding)
	{
		return outstanding < capacity;
	}

	/** @brief Reports whether another preparation worker restart is allowed. */
	constexpr bool CanRestartPreparationWorker(uint32_t attempts)
	{
		return attempts < kMaxPreparationWorkerRestarts;
	}

	/** @brief Reports whether a requested, enumerated interior may be consolidated. */
	constexpr bool CanConsolidateInterior(bool requested, bool enumerated, bool memoryDeferred)
	{
		return requested && enumerated && !memoryDeferred;
	}

	/** @brief Reports whether consolidation headroom improved by at least ten percent. */
	constexpr bool ConsolidationHeadroomImproved(uint64_t current, uint64_t previous)
	{
		return current > previous && current - previous >= (previous / 10u ? previous / 10u : 1u);
	}

	/** @brief Memory a deferred consolidation waits for, first read once the failed attempt has released its own. */
	struct ConsolidationHeadroom
	{
		bool blocked = false;
		std::optional<uint64_t> baseline{};

		/** @brief Reports whether enough memory became free since the first reading to try again. */
		constexpr bool Allows(uint64_t current)
		{
			if (!blocked)
				return true;
			if (baseline)
				return ConsolidationHeadroomImproved(current, *baseline);
			baseline = current;
			return false;
		}
	};

	/** @brief Wait after consolidation has run out of memory this many times in a row: 2 s, doubling up to 64 s. */
	constexpr uint32_t ConsolidationRetryDelayMs(uint32_t memoryFailures)
	{
		return 2000u << std::min(memoryFailures ? memoryFailures - 1u : 0u, 5u);
	}

	/** @brief Time without another finished cell before partial tiles are captured again. */
	inline constexpr uint32_t kCellSettleDelayMs = 250;

	/** @brief Reports when the count of finished cells, which load over many frames, stops changing. */
	struct CellSettleTimer
	{
		uint64_t cells = 0;
		int64_t deadline = 0;

		/** @brief Restarts the wait on a change; returns whether the cells have held still until the deadline. */
		constexpr bool Settled(uint64_t current, int64_t now, int64_t nextDeadline)
		{
			if (current != cells) {
				cells = current;
				deadline = nextDeadline;
			}
			return cells && now >= deadline;
		}
	};

	/** @brief Classification of one tile preparation result. */
	enum class TilePreparationOutcome
	{
		Retry,
		Ready,
		Partial,
		Empty,
		EmptyPartial
	};

	/** @brief Classifies a tile preparation result from validation, enumeration and content state. */
	constexpr TilePreparationOutcome ClassifyTilePreparation(bool validated, bool enumerated, bool complete, bool hasContent)
	{
		if (!validated)
			return TilePreparationOutcome::Retry;
		if (hasContent)
			return complete ? TilePreparationOutcome::Ready : TilePreparationOutcome::Partial;
		if (!enumerated)
			return TilePreparationOutcome::Retry;
		return complete ? TilePreparationOutcome::Empty : TilePreparationOutcome::EmptyPartial;
	}

	/** @brief Reports whether a failed refresh keeps the tile's contents; predictive tiles give theirs up to save memory. */
	constexpr bool KeepsPreviousContents(TilePreparationOutcome outcome, bool memoryDeferred, bool active)
	{
		return memoryDeferred ? active : outcome == TilePreparationOutcome::Retry;
	}
}
