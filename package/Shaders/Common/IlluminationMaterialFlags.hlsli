#ifndef ILLUMINATION_MATERIAL_FLAGS_HLSLI
#define ILLUMINATION_MATERIAL_FLAGS_HLSLI

#ifdef __cplusplus
#	include <cstdint>
namespace DX12
{
#	define MATERIAL_FLAG inline constexpr std::uint32_t
#else
#	define MATERIAL_FLAG static const uint
#endif

	MATERIAL_FLAG kIlluminationIce = 1u << 12;
	MATERIAL_FLAG kIlluminationSnow = 1u << 13;
	MATERIAL_FLAG kIlluminationProjectedSnow = 1u << 14;

#ifdef __cplusplus
}
#endif
#undef MATERIAL_FLAG
#endif
