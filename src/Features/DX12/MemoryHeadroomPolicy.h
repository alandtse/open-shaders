#pragma once

#include <algorithm>
#include <cstdint>

namespace DX12
{
	/** @brief Admits allocations against a short-lived reading of the free memory. */
	struct MemoryHeadroom
	{
		/** @brief Lifetime of one reading in milliseconds. */
		static constexpr uint64_t kReadingLifetimeMs = 16;

		uint64_t available = 0, pending = 0, expires = 0;

		/** @brief Returns the bytes left, taking a new reading when the last one expired or cannot cover the request. */
		template <class ReadFree>
		uint64_t Available(uint64_t bytes, uint64_t now, ReadFree&& readFree)
		{
			if (now >= expires || std::max<uint64_t>(bytes, 1u) > available) {
				const uint64_t free = readFree();
				available = free > pending ? free - pending : 0u;
				expires = now + kReadingLifetimeMs;
			}
			return available;
		}

		/** @brief Charges an allocation against the reading; the charge lasts until the next reading. */
		template <class ReadFree>
		bool Reserve(uint64_t bytes, uint64_t now, ReadFree&& readFree)
		{
			if (bytes > Available(bytes, now, readFree))
				return false;
			available -= bytes;
			pending += bytes;
			return true;
		}

		/** @brief Stops charging later readings for an allocation that the OS now accounts for. */
		void Release(uint64_t bytes) { pending -= bytes; }
	};
}
