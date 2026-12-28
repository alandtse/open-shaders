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
		uint32_t nativeShadow = 0;
		uint32_t nativeSourceIndex = 0;
	};

	struct alignas(16) NativeLightData : LightData
	{
		/** @brief Start with no native light or shadow assignment. */
		NativeLightData() : NativeLightData(LightData{}) {}
		/** @brief Initialize native indices for particles supplied as raster records. */
		explicit NativeLightData(const LightData& light) : LightData(light)
		{
			nativeShadow = DX12Native::kNoLightShadow;
			nativeSourceIndex = UINT32_MAX;
		}

		float4 nativeSpot{};  // Unit emitter direction; w = cone projection scale squared (-1 forced point).
	};
	static_assert(alignof(LightData) == 16 && sizeof(LightData) == 96);
	static_assert(alignof(NativeLightData) == 16 && sizeof(NativeLightData) == 112);

	struct alignas(16) PerFrame
	{
		float WaterContactShadowStrength;  // 0: water does not trace local contact shadows
		uint IlluminationScale;
		uint32_t ShadowMapSlots;  // total shadow map texture-array capacity
		// Removing this shifts ClusterSize off its required 16-byte boundary and the GPU reads
		// the cluster config from the wrong offsets. SharedData::LightLimitFixSettings mirrors it.
		uint SunLitHair;  // 1: the forward hair pass reuses the directional shadow the deferred hair pass stored
		// Cluster config (computed)
		uint ClusterSize[4];
		// Debug (last)
		uint EnableLightsVisualisation;
		uint LightsVisualisationMode;
		uint ClusteredLightCount;
		float SoftShadowScale;
		uint TexelSizedSunShadows;
		uint SmoothSunShadowEdges;
		float WaterReflectionStrength;
		uint32_t ReflectionControls;  // FP16 gloss adjustment and minimum gloss for opaque reflections

		bool operator==(const PerFrame&) const = default;
	};
	static_assert(alignof(PerFrame) == 16 && sizeof(PerFrame) % 16 == 0);
	// Compile-time size lock catches CPU/GPU cbuffer layout drift. STATIC_ASSERT_ALIGNAS_16
	// only enforces the 16-byte alignment / multiple-of-16 contract that HLSL constant
	// buffers require; it doesn't notice if a field is added, removed, or resized in a
	// way that still happens to land on a 16-byte boundary. The shader-side mirror is
	// SharedData::LightLimitFixSettings in package/Shaders/Common/SharedData.hlsli
	// (embedded in the shared FeatureData cbuffer at b6), and must match this layout
	// field-for-field. Update both sides when the layout changes, then bump this constant.
	static_assert(sizeof(PerFrame) == 64,
		"LightLimitFix::PerFrame layout drifted -- update SharedData::LightLimitFixSettings in package/Shaders/Common/SharedData.hlsli to match, then update this assert.");

	template <class Light>
	struct alignas(16) StrictLightBuffer
	{
		uint NumStrictLights;
		int RoomIndex;
		uint ShadowBitMask;
		uint FirstPerson;
		float4 WorldEyePosition;  ///< True world-camera eye for FP shadow projection (w unused).
		Light StrictLights[kStrictLightCapacity];
	};
	using StrictLightDataCB = StrictLightBuffer<LightData>;
	using NativeStrictLightDataCB = StrictLightBuffer<NativeLightData>;
	static_assert(sizeof(NativeStrictLightDataCB) == 32 + kStrictLightCapacity * sizeof(NativeLightData));
	static_assert(sizeof(StrictLightDataCB) == 32 + kStrictLightCapacity * sizeof(LightData));
}
