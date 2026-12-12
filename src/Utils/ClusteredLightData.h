#pragma once

#include "../../package/Shaders/Common/NativeLightShadowSlot.hlsli"
#include "PointLightFlags.h"

namespace ClusteredLighting
{
	inline constexpr uint32_t kMaxLights = 1024;
	inline constexpr uint32_t kStrictLightCapacity = 15;
	using LightFlags = PointLightFlags::Flags;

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
		stl::enumeration<LightFlags> lightFlags;
		uint32_t shadowMapIndex = 0;
		uint32_t nativeShadow = DX12Native::kNoLightShadow;
		uint32_t nativeSourceIndex = UINT32_MAX;
		float4 nativeSpot{};  // Unit emitter direction; w = cone projection scale squared (-1 forced point).
	};
	static_assert(alignof(LightData) == 16 && sizeof(LightData) == 112);

	struct alignas(16) PerFrame
	{
		uint EnableContactShadows;
		uint ContactShadowMaxSteps;
		float ContactShadowMaxDistance;
		float ContactShadowLength;
		float ContactShadowDepthThickness;
		float ContactShadowMinIntensity;
		uint32_t ShadowMapSlots;  // total shadow map texture-array capacity
		// Removing this shifts ClusterSize off its required 16-byte boundary and the GPU reads
		// the cluster config from the wrong offsets. SharedData::LightLimitFixSettings mirrors it.
		uint SunLitHair;  // 1: the forward hair pass reuses the directional shadow the deferred hair pass stored
		// Cluster config (computed)
		uint ClusterSize[4];
		// Debug (last)
		uint EnableLightsVisualisation;
		uint LightsVisualisationMode;
		uint EnableParticleContactShadows;
		uint ClusteredLightCount;
		float SoftShadowScale;
		float NativeShadowReach;
		float NativeShadowFade;
		uint pad0;
	};
	static_assert(alignof(PerFrame) == 16 && sizeof(PerFrame) == 80,
		"ClusteredLighting::PerFrame must match SharedData::LightLimitFixSettings.");

	struct alignas(16) StrictLightDataCB
	{
		uint NumStrictLights;
		int RoomIndex;
		uint ShadowBitMask;
		uint FirstPerson;
		float4 WorldEyePosition;  ///< True world-camera eye for FP shadow projection (w unused).
		LightData StrictLights[kStrictLightCapacity];
	};
	static_assert(alignof(StrictLightDataCB) == 16 && sizeof(StrictLightDataCB) == 32 + kStrictLightCapacity * sizeof(LightData));
}
