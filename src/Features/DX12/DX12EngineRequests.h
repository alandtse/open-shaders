#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>

namespace DX12
{
	enum class EnginePhase : uint8_t
	{
		Game,
		Render
	};
	enum class EngineOperation : uint8_t
	{
		RetireSceneModels,
		PublishPreparedScene
	};

	struct EngineRequestKey
	{
		uint64_t owner = 0, revision = 0, identity = 0;
		uint32_t scope = 0;
		EnginePhase phase = EnginePhase::Game;
		EngineOperation operation = EngineOperation::RetireSceneModels;
		bool operator==(const EngineRequestKey&) const = default;
	};

	struct EngineRequest
	{
		EngineRequestKey key;
		uint32_t priority = 0;
		uint64_t deadline = UINT64_MAX;
	};

	struct EngineRequestStats
	{
		uint64_t submitted = 0, coalesced = 0, rejected = 0, consumed = 0, canceled = 0;
		size_t pending = 0;
	};

	// Only value requests cross the boundary; the owning phase resolves identities and validates revisions before touching the engine.
	template <size_t Capacity = 64>
	class EngineRequestQueue
	{
	public:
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
