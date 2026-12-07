#pragma once

#include <algorithm>
#include <cstdint>
#include <span>
#include <vector>

namespace DX12Native
{
	// Partition indices are local to the shared vertex stream; invalid vertices and degenerate triangles remain excluded.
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

	struct CharacterPartitionCache
	{
		std::vector<uint16_t> source, validated;
		bool Matches(std::span<const uint16_t> indices) const
		{
			return source.size() == indices.size() && std::equal(source.begin(), source.end(), indices.begin());
		}
	};
}
