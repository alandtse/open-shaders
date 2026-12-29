#ifndef ILLUMINATION_FIRE_SOURCE_HLSLI
#define ILLUMINATION_FIRE_SOURCE_HLSLI

#ifdef __cplusplus
namespace DX12
{
#	define FIRE_CONST inline constexpr unsigned
#else
#	define FIRE_CONST static const uint
#endif
	FIRE_CONST kFireCapacity = 128u;
#undef FIRE_CONST

	/** @brief World-space fuel bed and height, followed by emission tint and signed opacity (negative for candles). */
	struct FireSource
	{
		float4 baseHeight;
		float4 tintCandle;
	};

#ifdef __cplusplus
	static_assert(sizeof(FireSource) == 2 * sizeof(float4));
}
#endif
#endif
