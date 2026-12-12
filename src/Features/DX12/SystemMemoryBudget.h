#pragma once

#include <Windows.h>
#include <algorithm>
#include <cstdint>
#include <mutex>

namespace DX12
{
	// Reservations cover simultaneous allocations until the OS accounts for their committed pages.
	inline std::mutex preparationMemoryMutex;
	inline uint64_t pendingPreparationBytes = 0;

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

	inline uint64_t AvailablePreparationMemory()
	{
		std::scoped_lock lock(preparationMemoryMutex);
		return AvailablePreparationMemoryLocked();
	}

	inline bool HasAvailableSystemMemory(uint64_t bytes)
	{
		return bytes <= AvailablePreparationMemory();
	}

	class PreparationMemoryReservation
	{
	public:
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
		~PreparationMemoryReservation()
		{
			if (reserved) {
				std::scoped_lock lock(preparationMemoryMutex);
				pendingPreparationBytes -= reserved;
			}
		}
		PreparationMemoryReservation(const PreparationMemoryReservation&) = delete;
		PreparationMemoryReservation& operator=(const PreparationMemoryReservation&) = delete;
		explicit operator bool() const noexcept { return admitted; }

	private:
		uint64_t reserved = 0;
		bool admitted = false;
	};

	struct PreparationMemoryDeferred
	{};
}
