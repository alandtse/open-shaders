#pragma once

#include "Utils/ContentHash.h"
#include "Utils/Hash.h"

#include <cstddef>
#include <span>

namespace DX12
{
	// Content key of one mesh; placements with equal keys share one bottom-level structure.
	[[nodiscard]] inline Util::ContentHash::Hash128 MeshKey(std::span<const std::byte> positions, std::span<const std::byte> indices)
	{
		return Util::ContentHash::CombineHashes(Util::ContentHash::HashBytes(positions.data(), positions.size()),
			Util::ContentHash::HashBytes(indices.data(), indices.size()));
	}

	struct MeshKeyHash
	{
		size_t operator()(const Util::ContentHash::Hash128& key) const noexcept
		{
			size_t signature = 0;
			Util::CombineHash(signature, static_cast<size_t>(key.high));
			Util::CombineHash(signature, static_cast<size_t>(key.low));
			return signature;
		}
	};
}
