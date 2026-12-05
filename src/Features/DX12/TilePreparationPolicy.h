#pragma once

#include <cstdint>
#include <cstddef>

namespace DX12
{
	inline constexpr uint32_t kMaxPreparationWorkerRestarts = 3;

	constexpr bool PreparationWorkerAcceptsRequest(unsigned capacity, std::size_t outstanding)
	{
		return outstanding < capacity;
	}

	constexpr bool CanRestartPreparationWorker(uint32_t attempts)
	{
		return attempts < kMaxPreparationWorkerRestarts;
	}

	// Consolidation describes residency, not light inventory, spatial extent or complete material coverage.
	constexpr bool CanConsolidateInterior(bool requested, bool enumerated, bool memoryDeferred)
	{
		return requested && enumerated && !memoryDeferred;
	}

	constexpr bool ConsolidationHeadroomImproved(uint64_t current, uint64_t previous)
	{
		return current > previous && current - previous >= (previous / 10u ? previous / 10u : 1u);
	}

	/** @brief Only a non-truncated whole-interior result can seed subdivided requests. */
	constexpr bool CanReuseWholeInterior(bool attempted, bool consolidated, bool validated, bool enumerated,
		bool budgetExceeded, bool captureBudgetExceeded, bool rejectedLights, bool allEligibleExtracted)
	{
		return attempted && !consolidated && validated && enumerated && !budgetExceeded &&
		       !captureBudgetExceeded && !rejectedLights && allEligibleExtracted;
	}

	enum class TilePreparationOutcome
	{
		Retry,
		Ready,
		Partial,
		Empty,
		EmptyPartial
	};

	/** @brief A finished empty enumeration is terminal, but only complete coverage proves emptiness. */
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
}
