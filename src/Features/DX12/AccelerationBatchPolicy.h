#pragma once

#include <cstdint>
#include <vector>

namespace DX12Native
{
	/** @brief Where each compacted bottom level goes in the one buffer that replaces a batch's result buffer. */
	struct CompactedPlan
	{
		std::vector<uint64_t> offsets;
		uint64_t bytes = 0;
	};

	/**
	 * @brief Packs compacted sizes at aligned offsets. Empty when a size is zero or the packed buffer would commit
	 * no fewer pages than the buffer it replaces. Both alignments are powers of two.
	 */
	inline CompactedPlan PlanCompaction(const std::vector<uint64_t>& a_sizes, uint64_t a_alignment, uint64_t a_replacedBytes, uint64_t a_pageBytes)
	{
		const auto align = [](uint64_t a_bytes, uint64_t a_to) { return (a_bytes + a_to - 1) & ~(a_to - 1); };
		CompactedPlan plan;
		plan.offsets.reserve(a_sizes.size());
		for (const uint64_t size : a_sizes) {
			if (!size)
				return {};
			const uint64_t offset = align(plan.bytes, a_alignment);
			plan.offsets.push_back(offset);
			plan.bytes = offset + size;
		}
		return align(plan.bytes, a_pageBytes) < align(a_replacedBytes, a_pageBytes) ? plan : CompactedPlan{};
	}

	/** @brief Committed upload plus scratch bytes a batch may reach past its first build, so one submission never takes the whole budget. */
	inline constexpr uint64_t kBottomBatchTransientBytes = 32ull << 20;
	inline constexpr uint64_t kBottomBatchDuringSurfaceBytes = kBottomBatchTransientBytes / 4;

	/** @brief Bytes one bottom-level build needs: its vertices and indices, its scratch, and its result. */
	struct BottomRequest
	{
		uint64_t sourceBytes = 0, scratchBytes = 0, resultBytes = 0;
	};

	/** @brief Where one planned build reads its geometry, scratches and writes its result inside the shared buffers. */
	struct BottomSlice
	{
		uint64_t source = 0, scratch = 0, result = 0;
	};

	/** @brief The leading requests that fit, with the sizes of the shared upload, scratch and result buffers. */
	struct BottomBatch
	{
		std::vector<BottomSlice> slices;
		uint64_t sourceBytes = 0, scratchBytes = 0, resultBytes = 0;
		bool overBudget = false;

		/**
		 * @brief Packs a request at the next aligned offsets of the three shared buffers. Refuses it when the
		 * committed total would pass the allowance (setting overBudget), or when the batch already holds a build and
		 * the shared buffers would pass kBottomBatchTransientBytes. a_allocation(bytes, unorderedAccess) returns the
		 * size the device commits for a buffer; a_alignment is a power of two.
		 */
		template <class Allocation>
		bool Add(const BottomRequest& a_request, uint64_t a_alignment, uint64_t a_allowance, Allocation&& a_allocation, uint64_t a_transientLimit = kBottomBatchTransientBytes)
		{
			const auto align = [&](uint64_t a_bytes) { return (a_bytes + a_alignment - 1) & ~(a_alignment - 1); };
			const uint64_t source = align(sourceBytes);
			const uint64_t scratch = align(scratchBytes);
			const uint64_t result = align(resultBytes);
			const uint64_t shared = a_allocation(source + a_request.sourceBytes, false) + a_allocation(scratch + a_request.scratchBytes, true);
			if (shared + a_allocation(result + a_request.resultBytes, true) > a_allowance) {
				overBudget = true;
				return false;
			}
			if (!slices.empty() && shared > a_transientLimit)
				return false;
			slices.push_back({ source, scratch, result });
			sourceBytes = source + a_request.sourceBytes;
			scratchBytes = scratch + a_request.scratchBytes;
			resultBytes = result + a_request.resultBytes;
			return true;
		}
	};
}
