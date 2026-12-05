#pragma once

#include "Utils/ContentHash.h"

#include <cstddef>
#include <span>

namespace DX12
{
	/** @brief Content key of one mesh; placements with equal keys share one bottom-level structure. */
	[[nodiscard]] inline Util::ContentHash::Hash128 MeshKey(std::span<const std::byte> positions, std::span<const std::byte> indices, bool alpha = false)
	{
		const auto geometry = Util::ContentHash::CombineHashes(Util::ContentHash::HashBytes(positions.data(), positions.size()),
			Util::ContentHash::HashBytes(indices.data(), indices.size()));
		return alpha ? Util::ContentHash::CombineHashes(geometry, Util::ContentHash::HashString("NativeAlphaNonOpaque")) : geometry;
	}

	struct MeshKeyHash
	{
		size_t operator()(const Util::ContentHash::Hash128& key) const noexcept { return static_cast<size_t>(key.low); }
	};
}
