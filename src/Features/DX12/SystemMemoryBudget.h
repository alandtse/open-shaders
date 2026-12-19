#pragma once

#include <Windows.h>
#include <algorithm>
#include <cstdint>
#include <mutex>

namespace DX12
{
	/** @brief Guards pending preparation memory reservations. */
	inline std::mutex preparationMemoryMutex;
	/** @brief Bytes reserved for in-flight preparation allocations until the OS accounts for them. */
	inline uint64_t pendingPreparationBytes = 0;

	/** @brief Returns available system memory minus pending reservations while the lock is held. */
	inline uint64_t AvailablePreparationMemoryLocked()
	{
		MEMORYSTATUSEX memory{};
		memory.dwLength = sizeof(memory);
		if (!GlobalMemoryStatusEx(&memory))
			return 0;
		const auto remaining = [](uint64_t available, uint64_t total) -> uint64_t {
			const auto reserve = (total / 100u) * 4u;
			return available > reserve ? available - reserve : 0ull;
		};
		const uint64_t available = (std::min)(remaining(memory.ullAvailPhys, memory.ullTotalPhys),
			remaining(memory.ullAvailPageFile, memory.ullTotalPageFile));
		return available > pendingPreparationBytes ? available - pendingPreparationBytes : 0;
	}

	/** @brief Returns available system memory for preparation after pending reservations. */
	inline uint64_t AvailablePreparationMemory()
	{
		std::scoped_lock lock(preparationMemoryMutex);
		return AvailablePreparationMemoryLocked();
	}

	/** @brief Reports whether the requested preparation memory is available. */
	inline bool HasAvailableSystemMemory(uint64_t bytes)
	{
		return bytes <= AvailablePreparationMemory();
	}

	/** @brief Charges a preparation allocation against available system memory for its lifetime. */
	class PreparationMemoryReservation
	{
	public:
		/** @brief Reserves the requested bytes when enough system memory is available. */
		explicit PreparationMemoryReservation(uint64_t bytes)
		{
			if (!bytes) {
				admitted = true;
				return;
			}
			std::scoped_lock lock(preparationMemoryMutex);
			if (bytes <= AvailablePreparationMemoryLocked()) {
				reserved = bytes;
				admitted = true;
				pendingPreparationBytes += bytes;
			}
		}
		/** @brief Releases the reserved bytes. */
		~PreparationMemoryReservation()
		{
			if (reserved) {
				std::scoped_lock lock(preparationMemoryMutex);
				pendingPreparationBytes -= reserved;
			}
		}
		/** @brief Disables copying a reservation. */
		PreparationMemoryReservation(const PreparationMemoryReservation&) = delete;
		/** @brief Disables assigning a reservation. */
		PreparationMemoryReservation& operator=(const PreparationMemoryReservation&) = delete;
		/** @brief Reports whether the reservation was admitted. */
		explicit operator bool() const noexcept { return admitted; }

	private:
		uint64_t reserved = 0;
		bool admitted = false;
	};

	/** @brief Signals that a preparation allocation was deferred for memory. */
	struct PreparationMemoryDeferred
	{};
}
