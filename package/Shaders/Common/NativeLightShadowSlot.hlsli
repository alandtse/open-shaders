#ifndef NATIVE_LIGHT_SHADOW_SLOT_HLSLI
#define NATIVE_LIGHT_SHADOW_SLOT_HLSLI
#ifdef __cplusplus
#include <cstdint>
namespace DX12Native {
inline constexpr uint32_t kNoLightShadow = 0x3fffffffu;
}
#else
static const uint kNoLightShadow = 0x3fffffffu;
#endif
#endif
