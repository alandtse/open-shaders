#pragma once

#include "Utils/ObjectAddress.h"

#include <atomic>
#include <cstdint>

namespace Util
{
	/**
	 * @brief Reads one child of a node whose child array another thread may be resizing.
	 * @details The engine raises the capacity before it installs the larger storage, so a slot at or past free_idx()
	 *          can lie outside the allocation. This narrows the race; it cannot protect storage that is freed during the read.
	 * @param a_children An RE::NiTObjectArray of smart pointers.
	 * @return The child, or null for an empty, out-of-range or implausible slot.
	 */
	template <class Children>
	[[nodiscard]] auto ReadChildSlot(const Children& a_children, std::uint16_t a_index) noexcept -> decltype(a_children.begin()->get())
	{
		// Growing installs storage before raising the count and shrinking does the reverse, so the count must cover the slot on both sides of the storage read.
		if (a_index >= a_children.free_idx())
			return nullptr;
		std::atomic_signal_fence(std::memory_order_seq_cst);
		const auto* slots = a_children.begin();
		std::atomic_signal_fence(std::memory_order_seq_cst);
		if (!slots || a_index >= a_children.free_idx())
			return nullptr;
		auto* child = slots[a_index].get();
		return IsPlausibleObjectAddress(reinterpret_cast<std::uintptr_t>(child)) ? child : nullptr;
	}

	/**
	 * @brief Visits the children of a node whose child array another thread may be resizing, skipping empty slots.
	 * @param a_children An RE::NiTObjectArray of smart pointers.
	 * @param a_visit Called with each child; return false to stop.
	 */
	template <class Children, class Visitor>
	void VisitChildSlots(const Children& a_children, Visitor&& a_visit)
	{
		for (std::uint16_t index = 0; index < a_children.free_idx(); ++index) {
			if (auto* child = ReadChildSlot(a_children, index); child && !a_visit(child))
				return;
		}
	}
}
