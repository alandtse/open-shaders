#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace DX12Native
{
	/** @brief One skinned character vertex in the layout that CharacterSkinning.hlsl6 reads. */
	struct CharacterVertex
	{
		std::array<float, 3> position;
		std::array<uint32_t, 4> bones;
		std::array<float, 4> weights;
		/** @brief Compares two vertices. */
		bool operator==(const CharacterVertex&) const = default;
	};

	/** @brief Decoded vertices and indices of one character part, already offset for its place in the group's buffers. */
	struct CharacterPartGeometry
	{
		uint32_t firstVertex = 0, firstIndex = 0;
		std::vector<CharacterVertex> vertices;
		std::vector<uint32_t> indices;

		/** @brief Reports whether the part connects the same vertices in the same place. */
		bool SameTopology(const CharacterPartGeometry& other) const
		{
			return firstVertex == other.firstVertex && firstIndex == other.firstIndex && vertices.size() == other.vertices.size() && indices == other.indices;
		}
		/** @brief Compares two decoded parts. */
		bool operator==(const CharacterPartGeometry&) const = default;
	};

	using CharacterPartList = std::vector<std::shared_ptr<const CharacterPartGeometry>>;

	/** @brief Reports whether an acceleration structure built from one list can be refitted for the other. */
	inline bool SameCharacterTopology(const CharacterPartList& held, const CharacterPartList& next)
	{
		if (held.size() != next.size())
			return false;
		for (size_t i = 0; i < next.size(); ++i)
			if (held[i] != next[i] && !held[i]->SameTopology(*next[i]))
				return false;
		return true;
	}

	/** @brief Visits the parts of next that buffers filled from held do not contain yet. */
	template <class Visitor>
	void ForEachChangedPart(const CharacterPartList& held, const CharacterPartList& next, Visitor&& visit)
	{
		for (size_t i = 0; i < next.size(); ++i)
			if (i >= held.size() || held[i] != next[i])
				visit(*next[i]);
	}
}
