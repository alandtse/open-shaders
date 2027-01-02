#pragma once

#include <cstdint>
#include <unordered_map>

namespace DX12Native
{
	/** @brief Tells keys that keep coming back from keys that change every frame, so that only lasting ones are worth a cached result. */
	template <class Key, class Hash>
	class StableKeyTracker
	{
	public:
		/** @brief Frames a key has to be seen for before it counts as stable. */
		static constexpr int32_t kStableFrames = 30;
		/** @brief Longest gap between two sightings that does not start the count again. */
		static constexpr int32_t kMaxGapFrames = 2;

		/** @brief Drops the keys that were not seen lately. */
		void BeginFrame(uint32_t frame)
		{
			std::erase_if(sightings, [frame](const auto& item) { return Elapsed(item.second.last, frame) > kMaxGapFrames; });
		}

		/** @brief Records a key and reports whether it has lasted long enough. */
		bool Observe(const Key& key, uint32_t frame)
		{
			auto& seen = sightings.try_emplace(key, Sighting{ frame, frame }).first->second;
			seen.last = frame;
			return Elapsed(seen.first, frame) >= kStableFrames;
		}

		/** @brief Returns the number of keys being followed. */
		size_t Size() const { return sightings.size(); }

	private:
		/** @brief Frames between two frame numbers, negative when a prepared frame is ahead of the current one. */
		static int32_t Elapsed(uint32_t from, uint32_t to) { return int32_t(to - from); }

		struct Sighting
		{
			uint32_t first = 0, last = 0;
		};
		std::unordered_map<Key, Sighting, Hash> sightings;
	};
}
