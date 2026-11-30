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
NLS_CONST NLS_UINT kNoLightShadowIndex = 0xfffu;
NLS_CONST NLS_UINT kNoLightShadow = 0xffffffu;
NLS_CONST NLS_UINT kLightShadowCheckerboard = 1u << 24u;
NLS_CONST NLS_UINT kLightShadowPhase = 1u << 25u;
NLS_FUNC NLS_UINT PackLightShadow(NLS_UINT current, NLS_UINT previous, NLS_UINT flags)
{
	return (current & 0xfffu) | ((previous & 0xfffu) << 12u) | flags;
}
NLS_FUNC NLS_UINT LightShadowCurrent(NLS_UINT packed) { return packed & 0xfffu; }
NLS_FUNC NLS_UINT LightShadowPrevious(NLS_UINT packed) { return (packed >> 12u) & 0xfffu; }
#ifdef __cplusplus
}
#endif
#undef NLS_CONST
#undef NLS_UINT
#undef NLS_FUNC
#endif
