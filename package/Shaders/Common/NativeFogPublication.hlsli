#ifndef NATIVE_FOG_PUBLICATION_HLSLI
#define NATIVE_FOG_PUBLICATION_HLSLI

// First 48 words: validity, receiver grid, emitter count, eye, slice
// parameters, and the historical view-projection and view matrices.
// Following pairs contain the indexed 64-bit occlusion generation.
#ifdef __cplusplus
#	include <cstdint>
namespace DX12Native
{
	inline constexpr uint32_t kFogPublicationMagic = 0x464F4732u;
	inline constexpr uint32_t kFogHeaderWords = 48u;
	inline constexpr uint32_t kFogEmitterCapacity = 1024u;
	inline constexpr uint32_t kFogMetadataWords = kFogHeaderWords + 2u * kFogEmitterCapacity;
	inline constexpr uint32_t kMaxFogPublicationAge = 2u;
}
#else
static const uint kFogPublicationMagic = 0x464F4732u;
static const uint kFogHeaderWords = 48u;
static const uint kFogEmitterCapacity = 1024u;
static const uint kFogMetadataWords = kFogHeaderWords + 2u * kFogEmitterCapacity;
#endif
#endif
