#pragma once

#include "../../../package/Shaders/Common/NativeFogPublication.hlsli"

#include <cstdint>
#include <cstring>

namespace DX12Native
{
	/** @brief A finite volume receiver grid using view-Z or ray-distance slices. */
	struct FogReceiverGrid
	{
		uint32_t width, height, depth;
		float4 slices;
		bool distanceSlices;
	};

	/** @brief Whether two receiver grids lay out the same froxels. */
	inline bool SameReceiverGrid(const FogReceiverGrid& a, const FogReceiverGrid& b)
	{
		return a.width == b.width && a.height == b.height && a.depth == b.depth &&
		       a.distanceSlices == b.distanceSlices && std::memcmp(&a.slices, &b.slices, sizeof(a.slices)) == 0;
	}

	/** @brief The scene and receiver state a fog visibility publication was traced for, or that a fog pass reads it under. */
	struct FogPublicationStamp
	{
		uint64_t contextEpoch = 0;
		uintptr_t sceneIdentity = 0;
		uint32_t scope = 0, cell = 0, receiverFrame = UINT32_MAX, characterFrame = UINT32_MAX;
		bool hasCharacters = false;
		uint64_t modeRevision = 0;
	};

	/** @brief Whether a fog pass may read a publication: the same scope, scene, context, cell and character state, at most kMaxFogPublicationAge frames old. */
	[[nodiscard]] constexpr bool FogPublicationAccepted(const FogPublicationStamp& a_published, const FogPublicationStamp& a_current) noexcept
	{
		return a_published.scope == a_current.scope && a_published.sceneIdentity == a_current.sceneIdentity &&
		       a_published.contextEpoch == a_current.contextEpoch && a_published.cell == a_current.cell &&
		       a_published.modeRevision == a_current.modeRevision &&
		       a_current.receiverFrame - a_published.receiverFrame <= kMaxFogPublicationAge &&
		       a_published.hasCharacters == a_current.hasCharacters &&
		       (!a_current.hasCharacters || a_current.receiverFrame - a_published.characterFrame <= kMaxFogPublicationAge);
	}
}
