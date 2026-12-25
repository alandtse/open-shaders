#pragma once

#include <cstddef>
#include <utility>

namespace LightingOwnership
{
	/** @brief Keep particle observation ahead of the features that hide a draw; only stale geometry is rejected before any reads. */
	template <bool ValidateFirst, class Validate, class Observe, class Filter>
	bool ShouldSkipRenderPass(Validate&& isStale, Observe&& observeParticles, Filter&& filterFeatures)
	{
		if constexpr (ValidateFirst) {
			if (isStale())
				return true;
		}
		return observeParticles() || filterFeatures();
	}

	/// Ordinary owners expose a live load flag. Session-based owners supply a predicate.
	struct GeometryActivation
	{
		const bool* loaded = nullptr;
		bool (*sessionActive)() = nullptr;

		/** @brief Checks whether the registered renderer currently owns geometry lighting. */
		bool IsEnabled() const { return loaded ? *loaded : sessionActive && sessionActive(); }
	};

	template <class Pointer>
	void CapturePayload(Pointer& captured, const Pointer& live)
	{
		captured = live;
	}

	template <class Pointer>
	auto PayloadForCollection(const Pointer& captured, const Pointer& live)
	{
		return captured.get() == live.get() ? captured.get() : nullptr;
	}

	template <class Queue, class Entry>
	bool TryEnqueue(Queue& queue, Entry& entry, std::size_t capacity)
	{
		if (queue.size() >= capacity)
			return false;
		queue.push_back(std::move(entry));
		return true;
	}
}
