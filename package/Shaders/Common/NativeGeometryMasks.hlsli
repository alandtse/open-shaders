#ifndef NATIVE_GEOMETRY_MASKS_HLSLI
#define NATIVE_GEOMETRY_MASKS_HLSLI
#ifdef __cplusplus
#	include <cstdint>
namespace DX12Native
{
#	define NATIVE_MASK_CONST inline constexpr uint32_t
#else
#	define NATIVE_MASK_CONST static const uint
#endif
	NATIVE_MASK_CONST kPreparedReceiver = 0x01u;
	NATIVE_MASK_CONST kPreparedCaster = 0x02u;
	NATIVE_MASK_CONST kRuntimeReceiver = 0x04u;
	NATIVE_MASK_CONST kRuntimeCaster = 0x08u;
	NATIVE_MASK_CONST kDynamicReceiver = 0x10u;
	NATIVE_MASK_CONST kDynamicCaster = 0x20u;
	NATIVE_MASK_CONST kIlluminationReceiver = 0x40u;
	NATIVE_MASK_CONST kTranslucentCaster = 0x80u;
	NATIVE_MASK_CONST kStaticReceivers = kPreparedReceiver | kRuntimeReceiver;
	NATIVE_MASK_CONST kStaticCasters = kPreparedCaster | kRuntimeCaster;
	NATIVE_MASK_CONST kIlluminationGeometry = kStaticReceivers | kStaticCasters | kIlluminationReceiver;
	NATIVE_MASK_CONST kMovingGeometry = kDynamicReceiver | kDynamicCaster;
	NATIVE_MASK_CONST kAllCasters = kStaticCasters | kDynamicCaster;
#undef NATIVE_MASK_CONST
#ifdef __cplusplus
}
#endif
#endif
