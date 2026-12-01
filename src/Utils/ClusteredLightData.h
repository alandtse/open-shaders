#pragma once

#include "../../package/Shaders/Common/NativeLightShadowSlot.hlsli"
#include "PointLightFlags.h"

namespace ClusteredLighting
{
	inline constexpr uint32_t kMaxLights = 1024;

	struct PositionOpt
	{
		float3 data;
		uint pad0;
	};

	struct alignas(16) LightData
	{
		float3 color;
		float fade = 1.0f;
		float radius;
		float invRadius;
		float fadeZone;
		float sizeBias;
		PositionOpt positionWS[2];
		uint128_t roomFlags = uint32_t(0);
		stl::enumeration<PointLightFlags::Flags> lightFlags;
		uint32_t shadowMapIndex = 0;
		uint32_t nativeShadow = DX12Native::kNoLightShadow;
		uint32_t nativeSourceIndex = UINT32_MAX;
		float4 nativeSpot{};  // Unit emitter direction; w = cone projection scale squared (-1 forced point).
	};
	static_assert(sizeof(LightData) == 112);
}
