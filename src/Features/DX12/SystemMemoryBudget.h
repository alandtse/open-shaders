#pragma once

#include "MemoryHeadroomPolicy.h"

#include <Windows.h>
#include <algorithm>
#include <cstdint>
#include <mutex>

namespace DX12
{
	/** @brief Guards pending preparation memory reservations. */
	inline std::mutex preparationMemoryMutex;
	/** @brief Free memory left for preparation after its in-flight allocations. */
	inline MemoryHeadroom preparationMemory;

	/** @brief Reads the free system memory above the reserve kept for the game. */
	inline uint64_t ReadFreePreparationMemory()
	{
		MEMORYSTATUSEX memory{};
		memory.dwLength = sizeof(memory);
		if (!GlobalMemoryStatusEx(&memory))
			return 0;
		const auto remaining = [](uint64_t available, uint64_t total) -> uint64_t {
			const auto reserve = (total / 100u) * 4u;
			return available > reserve ? available - reserve : 0ull;
		};
		return (std::min)(remaining(memory.ullAvailPhys, memory.ullTotalPhys),
			remaining(memory.ullAvailPageFile, memory.ullTotalPageFile));
	}

	/** @brief Returns the system memory left for preparation, read again if it does not cover the given bytes. */
	inline uint64_t AvailablePreparationMemory(uint64_t bytes = 0)
	{
		std::scoped_lock lock(preparationMemoryMutex);
		return preparationMemory.Available(bytes, GetTickCount64(), ReadFreePreparationMemory);
	}

	/** @brief Reports whether the requested preparation memory is available. */
	inline bool HasAvailableSystemMemory(uint64_t bytes)
	{
		return bytes <= AvailablePreparationMemory(bytes);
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
			if (preparationMemory.Reserve(bytes, GetTickCount64(), ReadFreePreparationMemory)) {
				reserved = bytes;
				admitted = true;
			}
		}
		/** @brief Releases the reserved bytes. */
		~PreparationMemoryReservation()
		{
			if (reserved) {
				std::scoped_lock lock(preparationMemoryMutex);
				preparationMemory.Release(reserved);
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
