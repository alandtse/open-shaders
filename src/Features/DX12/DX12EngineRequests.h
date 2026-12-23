#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>

namespace DX12
{
	/** @brief Execution phase that owns an engine request. */
	enum class EnginePhase : uint8_t
	{
		Game,
		Render
	};
	/** @brief Engine-side operations that cross the request boundary. */
	enum class EngineOperation : uint8_t
	{
		RetireSceneModels,
		PublishPreparedScene
	};

	/** @brief Identity and phase key of an engine request. */
	struct EngineRequestKey
	{
		uint64_t owner = 0, revision = 0, identity = 0;
		uint32_t scope = 0;
		EnginePhase phase = EnginePhase::Game;
		EngineOperation operation = EngineOperation::RetireSceneModels;
		/** @brief Compares two engine request keys. */
		bool operator==(const EngineRequestKey&) const = default;
	};

	/** @brief Queued engine request with priority and deadline. */
	struct EngineRequest
	{
		EngineRequestKey key;
		uint32_t priority = 0;
		uint64_t deadline = UINT64_MAX;
	};

	/** @brief Counters describing engine request queue activity. */
	struct EngineRequestStats
	{
		uint64_t submitted = 0, coalesced = 0, rejected = 0, consumed = 0, canceled = 0;
		size_t pending = 0;
	};

	/** @brief Bounded thread-safe queue of engine-phase requests. */
	template <size_t Capacity = 64>
	class EngineRequestQueue
	{
	public:
		/** @brief Adds or coalesces an engine request and reports whether it was accepted. */
		bool Request(EngineRequest request)
		{
			std::scoped_lock lock(mutex);
			if (!request.key.owner) {
				++stats.rejected;
				return false;
			}
			for (size_t i = 0; i < count; ++i) {
				auto& entry = pending[i];
				if (entry.key == request.key) {
					entry.priority = std::max(entry.priority, request.priority);
					entry.deadline = std::min(entry.deadline, request.deadline);
					++stats.coalesced;
					return true;
				}
			}
			if (count == pending.size()) {
				++stats.rejected;
				return false;
			}
			pending[count++] = request;
			++stats.submitted;
			return true;
		}

		/** @brief Removes the highest-priority matching request for an owner. */
		std::optional<EngineRequest> Take(uint64_t owner, EnginePhase phase, std::optional<EngineOperation> operation = {})
		{
			std::scoped_lock lock(mutex);
			size_t best = count;
			for (size_t i = 0; i < count; ++i) {
				const auto& entry = pending[i];
				if (entry.key.owner != owner || entry.key.phase != phase || (operation && entry.key.operation != *operation))
					continue;
				if (best == count || entry.priority > pending[best].priority ||
					(entry.priority == pending[best].priority && entry.deadline < pending[best].deadline))
					best = i;
			}
			if (best == count)
				return {};
			const auto result = pending[best];
			for (size_t i = best + 1; i < count; ++i)
				pending[i - 1] = pending[i];
			--count;
			++stats.consumed;
			return result;
		}

		/** @brief Removes all pending requests owned by an owner. */
		void CancelOwner(uint64_t owner)
		{
			std::scoped_lock lock(mutex);
			size_t kept = 0;
			for (size_t i = 0; i < count; ++i) {
				if (pending[i].key.owner == owner)
					++stats.canceled;
				else
					pending[kept++] = pending[i];
			}
			count = kept;
		}

		/** @brief Returns a copy of the queue counters and pending count. */
		EngineRequestStats Snapshot() const
		{
			std::scoped_lock lock(mutex);
			auto result = stats;
			result.pending = count;
			return result;
		}

	private:
		mutable std::mutex mutex;
		std::array<EngineRequest, Capacity> pending{};
		size_t count = 0;
		EngineRequestStats stats{};
	};
}
