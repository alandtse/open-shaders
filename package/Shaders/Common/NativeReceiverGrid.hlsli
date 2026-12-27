#ifndef NATIVE_RECEIVER_GRID_HLSLI
#define NATIVE_RECEIVER_GRID_HLSLI

#ifdef __cplusplus
namespace DX12Native
{
	inline constexpr unsigned kIlluminationScale = 2u;

	/** @brief Keep the final partial receiver block at odd internal render sizes. */
	constexpr unsigned ReceiverExtent(unsigned pixels)
	{
		return (pixels + kIlluminationScale - 1u) / kIlluminationScale;
	}
}
#else
static const uint kIlluminationScale = 2u;
#endif
#endif
