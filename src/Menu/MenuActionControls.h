#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace CSPluginAPI
{
	template <class State, std::size_t Count>
	class MenuActionControls
	{
		static_assert(Count <= 32);

	public:
		State Read(std::size_t index) const
		{
			return index < Count ? snapshots[index].load(std::memory_order_relaxed) : State{};
		}

		void Publish(std::size_t index, State state)
		{
			if (index < Count)
				snapshots[index].store(state, std::memory_order_relaxed);
		}

		bool IsHotkeyEnabled(std::size_t index) const
		{
			return index < Count && !(suppressed.load(std::memory_order_relaxed) & (std::uint32_t{ 1 } << index));
		}

		bool SetHotkeyEnabled(std::size_t index, bool enabled)
		{
			if (index >= Count)
				return false;
			const auto bit = std::uint32_t{ 1 } << index;
			if (enabled)
				suppressed.fetch_and(~bit, std::memory_order_relaxed);
			else
				suppressed.fetch_or(bit, std::memory_order_relaxed);
			return true;
		}

	private:
		std::array<std::atomic<State>, Count> snapshots{};
		std::atomic<std::uint32_t> suppressed{ 0 };
	};
}
