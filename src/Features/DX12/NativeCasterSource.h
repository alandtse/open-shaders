#pragma once

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace DX12
{
	/** @brief Use the GPU buffer as an opaque identity when the engine discarded a CPU stream. */
	[[nodiscard]] inline uintptr_t CasterStreamIdentity(const void* cpu, const void* gpu) noexcept
	{
		return reinterpret_cast<uintptr_t>(cpu ? cpu : gpu);
	}

	/** @brief Opaque identity of the geometry buffers a caster was captured from. */
	struct CasterSource
	{
		uintptr_t geometry = 0, vertices = 0, indices = 0;
		uint32_t vertexCount = 0, indexCount = 0, stride = 0, firstIndex = 0;
		/** @brief Compares two caster sources. */
		constexpr bool operator==(const CasterSource&) const = default;
		/** @brief Reports whether the caster source identifies complete geometry buffers. */
		[[nodiscard]] constexpr bool Valid() const noexcept
		{
			return geometry && vertices && indices && vertexCount && indexCount && stride && !firstIndex;
		}
	};

	/** @brief Reports whether a live caster source still matches a published source and transform. */
	[[nodiscard]] inline bool SameCasterSource(const CasterSource& published, const CasterSource& live,
		const std::array<float, 12>& publishedTransform, const std::array<float, 12>& liveTransform) noexcept
	{
		if (!published.Valid() || !live.Valid() || published != live)
			return false;
		for (std::size_t i = 0; i < publishedTransform.size(); ++i)
			if (!std::isfinite(publishedTransform[i]) || publishedTransform[i] != liveTransform[i])
				return false;
		return true;
	}
}
