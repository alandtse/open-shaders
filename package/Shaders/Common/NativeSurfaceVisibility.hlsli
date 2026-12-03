#ifndef NATIVE_SURFACE_VISIBILITY_HLSLI
#define NATIVE_SURFACE_VISIBILITY_HLSLI
#ifdef __cplusplus
#	include <cstdint>
#	include <algorithm>
#	include "NativeShadowRT.hlsli"
namespace DX12Native
{
#	define SURFACE_CONST inline constexpr
#else
#	include "Common/NativeShadowRT.hlsli"
#	define SURFACE_CONST static const
#endif
	// Atlas: allocator counter, immutable camera/identity header, one pointer
	// per receiver, then variable-sized cluster-local visibility bitsets.
	SURFACE_CONST uint kSurfaceAtlasWidth = 8192u;
	SURFACE_CONST uint kSurfaceMaxAtlasRows = 16384u;
	SURFACE_CONST uint kSurfaceTokenStart = 64u;
	SURFACE_CONST uint kSurfaceHeaderWords = kSurfaceTokenStart + 2u * kMaxLightVisibilitySlots;
	SURFACE_CONST uint kSurfaceHistoryFrames = 2u;
#ifdef __cplusplus
	inline constexpr uint SurfaceAtlasRows(uint64_t pixels, uint64_t payloadWords)
	{
		const auto words = uint64_t(kSurfaceHeaderWords) + pixels + payloadWords;
		return uint(std::min<uint64_t>(kSurfaceMaxAtlasRows, (words + kSurfaceAtlasWidth - 1) / kSurfaceAtlasWidth));
	}
}
#else
uint2 NativeSurfaceTexel(uint offset)
{
	return uint2(offset % kSurfaceAtlasWidth, offset / kSurfaceAtlasWidth);
}
#endif
#undef SURFACE_CONST
#endif
