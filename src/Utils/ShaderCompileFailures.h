#pragma once

#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_set>
#include <utility>

namespace Util
{
	class ShaderCompileFailures
	{
	public:
		/** @brief Start an attempt unless this shader already failed in the current generation. */
		std::optional<uint64_t> Begin(const std::string& key)
		{
			std::lock_guard lock(mutex);
			if (failures.contains(key))
				return std::nullopt;
			return generation;
		}

		/** @brief Remember a failed attempt only while its source generation is current. */
		void Record(std::string key, uint64_t attemptGeneration)
		{
			std::lock_guard lock(mutex);
			if (attemptGeneration == generation)
				failures.insert(std::move(key));
		}

		/** @brief Allow retries and discard failures from attempts already in flight. */
		void Clear()
		{
			std::lock_guard lock(mutex);
			++generation;
			failures.clear();
		}

		/** @brief Counts Clear() calls; a change means failed compiles may now succeed. */
		uint64_t Generation()
		{
			std::lock_guard lock(mutex);
			return generation;
		}

	private:
		std::mutex mutex;
		std::unordered_set<std::string> failures;
		uint64_t generation = 0;
	};
}
