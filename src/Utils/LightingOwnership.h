#pragma once

#include <cstddef>
#include <utility>

namespace LightingOwnership
{
	template <class IsLighting, class Populate>
	bool PopulateIfOwned(bool enabled, bool lightingOnly, IsLighting&& isLighting, Populate&& populate)
	{
		if (!enabled || (lightingOnly && !isLighting()))
			return false;
		populate();
		return true;
	}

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
