#pragma once

#include "Utils/VideoMemoryLedger.h"

#include <DirectXTex.h>
#include <algorithm>
#include <cstdint>
#include <d3d11.h>

namespace Util
{
	/** @brief Estimated bytes of one texture array slice with all its mips, or 0 for a format without a known size. */
	inline uint64_t TextureBytes(DXGI_FORMAT a_format, uint32_t a_width, uint32_t a_height, uint32_t a_depth, uint32_t a_mipLevels)
	{
		uint64_t bytes = 0;
		for (uint32_t mip = 0; mip < a_mipLevels; ++mip) {
			size_t rowPitch = 0, slicePitch = 0;
			if (FAILED(DirectX::ComputePitch(a_format, std::max(1u, a_width >> mip), std::max(1u, a_height >> mip), rowPitch, slicePitch)))
				return 0;
			bytes += uint64_t{ slicePitch } * std::max(1u, a_depth >> mip);
		}
		return bytes;
	}

	/** @brief Which of the game's groups a resource it created belongs to. */
	constexpr VideoMemoryGroup GameGroup(D3D11_RESOURCE_DIMENSION a_dimension, UINT a_bindFlags)
	{
		if (a_dimension == D3D11_RESOURCE_DIMENSION_BUFFER)
			return VideoMemoryGroup::GameBuffers;
		if (a_bindFlags & D3D11_BIND_DEPTH_STENCIL)
			return VideoMemoryGroup::GameDepth;
		if (a_bindFlags & (D3D11_BIND_RENDER_TARGET | D3D11_BIND_UNORDERED_ACCESS))
			return VideoMemoryGroup::GameRenderTargets;
		return VideoMemoryGroup::GameTextures;
	}
}
