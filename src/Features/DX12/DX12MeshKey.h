#pragma once

#include "Utils/ContentHash.h"
#include "Utils/Hash.h"

#include <cstddef>
#include <span>

namespace DX12
{
	/** @brief Hashes a mesh's positions and indices into a content key shared by equal placements. */
	[[nodiscard]] inline Util::ContentHash::Hash128 MeshKey(std::span<const std::byte> positions, std::span<const std::byte> indices)
	{
		return Util::ContentHash::CombineHashes(Util::ContentHash::HashBytes(positions.data(), positions.size()),
			Util::ContentHash::HashBytes(indices.data(), indices.size()));
	}

	/** @brief Hashes a mesh content key for unordered containers. */
	struct MeshKeyHash
	{
		/** @brief Returns a combined hash of both halves of the content hash. */
		size_t operator()(const Util::ContentHash::Hash128& key) const noexcept
		{
			size_t signature = 0;
			Util::CombineHash(signature, static_cast<size_t>(key.high));
			Util::CombineHash(signature, static_cast<size_t>(key.low));
			return signature;
		}
	};
}
