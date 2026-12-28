#ifndef ILLUMINATION_HIT_HLSLI
#define ILLUMINATION_HIT_HLSLI

#ifdef __cplusplus
namespace DX12Native
{
#	define HIT_CONST inline constexpr uint32_t
#	define HIT_UINT uint32_t
#else
#	define HIT_CONST static const uint
#	define HIT_UINT uint
#endif
	HIT_CONST kHitTextureSide = 32;
	HIT_CONST kHitGeometrySlots = 4096;
	HIT_CONST kHitNoResource = 0xffffffffu;
	HIT_CONST kHitGI = 1u;
	HIT_CONST kHitReflection = 2u;
	HIT_CONST kHitWater = 4u;
	HIT_CONST kHitOffscreenGI = 8u;
	HIT_CONST kHitOffscreenReflection = 16u;
	HIT_CONST kHitShadows = 32u;
	HIT_CONST kHitClusters = 64u;
	HIT_CONST kHitRecordDistances = 128u;
	HIT_CONST kHitAO = 256u;
	HIT_CONST kHitScreenAO = 512u;
	HIT_CONST kHitRayAO = 1024u;
	HIT_CONST kHitSpecularGI = 2048u;
	HIT_CONST kHitAORadiusShift = 16u;
	HIT_CONST kHitAOStrengthShift = 24u;
	HIT_CONST kHitAOQuantization = 255u;
	HIT_CONST kHitSignals = kHitGI | kHitReflection | kHitAO | kHitSpecularGI;
	HIT_CONST kHitAmbientAxes = 6;
	HIT_CONST kHitLightVectors = kHitAmbientAxes + 2;

	struct HitInstance
	{
		HIT_UINT geometry, offset, firstPart, partCount;
	};

	struct HitPart
	{
		HIT_UINT firstTriangle, textureIndex, flags, hasUV;
		float3 tint;
		HIT_UINT alphaCutoff;
		float3 emission;
		HIT_UINT reserved;
	};

	struct HitTexture
	{
		float3 average;
		HIT_UINT tile;
	};

	struct HitLight
	{
		float4 positionRadius, colorFade, spot, attenuation;
	};

#ifdef __cplusplus
	static_assert(sizeof(HitInstance) == 16 && sizeof(HitPart) == 48 && sizeof(HitTexture) == 16 && sizeof(HitLight) == 64);
}
#endif
#undef HIT_CONST
#undef HIT_UINT
#endif
