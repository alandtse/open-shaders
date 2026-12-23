#pragma once

#include <algorithm>
#include <cstdint>
#include <span>
#include <vector>

namespace DX12Native
{
	/** @brief Keeps triangles whose vertices are valid and distinct. */
	inline std::vector<uint16_t> ValidateCharacterTriangles(std::span<const uint16_t> source, const std::vector<bool>& validVertices)
	{
		std::vector<uint16_t> result;
		result.reserve(source.size());
		for (size_t i = 0; i + 2 < source.size(); i += 3) {
			const auto a = source[i], b = source[i + 1], c = source[i + 2];
			if (a >= validVertices.size() || b >= validVertices.size() || c >= validVertices.size() ||
				a == b || b == c || a == c || !validVertices[a] || !validVertices[b] || !validVertices[c])
				continue;
			result.insert(result.end(), { a, b, c });
		}
		return result;
	}

	/** @brief Caches the source and validated triangle partitions of one character mesh. */
	struct CharacterPartitionCache
	{
		std::vector<uint16_t> source, validated;
		/** @brief Reports whether the source partition still matches the current index buffer. */
		bool Matches(std::span<const uint16_t> indices) const
		{
			return source.size() == indices.size() && std::equal(source.begin(), source.end(), indices.begin());
		}
	};
}
