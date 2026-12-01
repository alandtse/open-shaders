#ifndef NATIVE_LIGHT_SHADOW_SLOT_HLSLI
#define NATIVE_LIGHT_SHADOW_SLOT_HLSLI
#ifdef __cplusplus
#include <cstdint>
namespace DX12Native {
#define NLS_CONST inline constexpr
#define NLS_UINT uint32_t
#define NLS_FUNC inline constexpr
#else
#define NLS_CONST static const
#define NLS_UINT uint
#define NLS_FUNC
#endif
// NativeLLF publishes at most 1024 lights. Three ten-bit indices plus
// two history-presence bits fit in the existing uint32 raster ABI.
NLS_CONST NLS_UINT kLightShadowIndexCapacity = 1024u;
NLS_CONST NLS_UINT kNoLightShadowIndex = 1024u;
// Unreachable encoding: absent history indices are always packed as zero.
NLS_CONST NLS_UINT kNoLightShadow = 0x3fffffffu;
NLS_CONST NLS_UINT kLightShadowHasPrevious = 1u << 30u;
NLS_CONST NLS_UINT kLightShadowHasOlder = 1u << 31u;
NLS_FUNC NLS_UINT PackLightShadow(NLS_UINT current, NLS_UINT previous, NLS_UINT older)
{
	if (current >= kLightShadowIndexCapacity) return kNoLightShadow;
	return current | (previous < kLightShadowIndexCapacity ? (previous << 10u) | kLightShadowHasPrevious : 0u) |
		(older < kLightShadowIndexCapacity ? (older << 20u) | kLightShadowHasOlder : 0u);
}
NLS_FUNC NLS_UINT LightShadowCurrent(NLS_UINT packed) { return packed == kNoLightShadow ? kNoLightShadowIndex : packed & 1023u; }
NLS_FUNC NLS_UINT LightShadowPrevious(NLS_UINT packed) { return (packed & kLightShadowHasPrevious) ? ((packed >> 10u) & 1023u) : kNoLightShadowIndex; }
NLS_FUNC NLS_UINT LightShadowOlder(NLS_UINT packed) { return (packed & kLightShadowHasOlder) ? ((packed >> 20u) & 1023u) : kNoLightShadowIndex; }
#ifdef __cplusplus
}
#endif
#undef NLS_CONST
#undef NLS_UINT
#undef NLS_FUNC
#endif
