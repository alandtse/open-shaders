#pragma once
#include <cstdint>
#include <limits>

namespace DX12Native
{
	/** @brief Chooses where the next buffer goes in a sequence of fixed-size heap pages. */
	class HeapPageCursor
	{
	public:
		/** @brief Bytes in one shared page. */
		static constexpr uint64_t kPageBytes = 8ull * 1024ull * 1024ull;
		/** @brief Placement alignment that D3D12 requires for buffers. */
		static constexpr uint64_t kAlignment = 64ull * 1024ull;

		/** @brief Offset in the page, the aligned size, and the page to create first when it is not zero. */
		struct Placement
		{
			uint64_t offset = 0, bytes = 0, newPageBytes = 0;
		};

		/** @brief Places a buffer without reserving it; one larger than a page gets a heap of its own size. */
		[[nodiscard]] constexpr Placement Place(uint64_t bytes) const
		{
			const uint64_t aligned = bytes > std::numeric_limits<uint64_t>::max() - (kAlignment - 1) ?
			                             std::numeric_limits<uint64_t>::max() :
			                             (bytes + kAlignment - 1) / kAlignment * kAlignment;
			if (aligned > kPageBytes)
				return { 0, aligned, aligned };
			if (aligned > kPageBytes - used)
				return { 0, aligned, kPageBytes };
			return { used, aligned, 0 };
		}

		/** @brief Reserves a created placement and reports whether its new page takes over from the current one. */
		constexpr bool Commit(const Placement& placement)
		{
			if (placement.newPageBytes > kPageBytes)
				return false;
			used = placement.offset + placement.bytes;
			return placement.newPageBytes != 0;
		}

	private:
		uint64_t used = kPageBytes;
	};
}
