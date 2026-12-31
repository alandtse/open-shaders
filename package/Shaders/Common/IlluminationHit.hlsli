#ifndef ILLUMINATION_HIT_HLSLI
#define ILLUMINATION_HIT_HLSLI
#ifdef __cplusplus
#	include "IlluminationPhysical.hlsli"
namespace DX12Native
{
#	define HIT_CONST inline constexpr uint32_t
#	define HIT_UINT uint32_t
#else
#	include "Common/IlluminationPhysical.hlsli"
#	define HIT_CONST static const uint
#	define HIT_UINT uint
#endif
	HIT_CONST kHitTextureSide = 32;
	HIT_CONST kHitHasTangent = 1u;
	HIT_CONST kHitHasColor = 2u;
	HIT_CONST kHitHasWeights = 4u;
HIT_CONST kPrimaryRecordBytes = 12u;
HIT_CONST kPrimaryMoving = 1u << 31u;
HIT_CONST kPrimaryBaryMax = 65535u;
	// A window mask holds one byte of openness per texel, sharp first and then averaged over whole panes of glass.
	HIT_CONST kHitMaskSide = 256;
	HIT_CONST kHitMaskCoarseSide = 16;
	HIT_CONST kHitGeometrySlots = 4096;
	HIT_CONST kHitNoResource = 0xffffffffu;
	HIT_CONST kHitMissingTexture = kHitNoResource - 1u;
	// Roughness and specular multipliers packed as two half-float ones.
	HIT_CONST kHitUnitScales = 0x3c003c00u;
	// High bits of HitInstance.materialKey skip part lookups on unmodified or opaque surfaces.
	HIT_CONST kHitHasResponse = 1u << 31u;
	HIT_CONST kHitHasThinSheet = 1u << 30u;
	// Lamp reference that skips its own fixture test, for a glowing surface.
	HIT_CONST kHitAnyFixture = 0xffffffffu;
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
	// These two AO mode bits are consumed by DX11. The secondary dispatch carries only kHitAO.
	HIT_CONST kHitCoarseGrid = kHitScreenAO;
	HIT_CONST kHitCounters = kHitRayAO;
	HIT_CONST kHitMoving = 1u << 11u;
	HIT_CONST kHitTracedLamps = 1u << 12u;
	HIT_CONST kHitTranslucent = 1u << 13u;
	HIT_CONST kHitGlowLamps = 1u << 14u;
	HIT_CONST kHitWindowSun = 1u << 15u;
	HIT_CONST kHitAORadiusShift = 16u;
	HIT_CONST kHitAOStrengthShift = 24u;
	HIT_CONST kHitAOQuantization = 255u;
	HIT_CONST kHitSignals = kHitGI | kHitReflection | kHitAO;
	HIT_CONST kSecondarySunOff = 0u;
	HIT_CONST kSecondarySunInterior = 1u;
	HIT_CONST kSecondarySunExterior = 2u;
	HIT_CONST kHitAmbientAxes = 6;
	HIT_CONST kHitLightVectors = kHitAmbientAxes + 2;

#ifdef __cplusplus
	inline constexpr
#endif
	HIT_UINT HitAttributeStride(HIT_UINT flags)
	{
		const HIT_UINT corners = 3u;
		const HIT_UINT words = ((flags & kHitHasTangent) ? 1u : 0u) +
		                       ((flags & kHitHasWeights) ? 2u * corners : ((flags & kHitHasColor) ? corners : 0u));
		return words * 4u;
	}

	struct HitInstance
	{
		HIT_UINT geometry, offset, firstPart, partCount;
		HIT_UINT reference, lampFixture, materialKey, attributes, attributeFlags;
	};

	struct HitPart
	{
		HIT_UINT firstTriangle, textureIndex, flags, hasUV;
		float3 tint;
		HIT_UINT alphaCutoff;
		float3 emission;
		HIT_UINT glowTexture;
		HIT_UINT maskTexture, responseTexture, responseScales;
		HIT_UINT physicalOffset, firstLayer, addressFlags;
	};

	struct HitPhysical
	{
		HitPhysicalParams params;
		HIT_UINT normalTexture, heightTexture, featureTexture, feature2Texture;
	};

	struct HitTexture
	{
		float3 average;
		HIT_UINT tile;
		float averageAlpha;
		HIT_UINT detailTile, side, mip;
	};

	struct HitLight
	{
		// W of the colour is the widest caster clearance. MeasureLamps adds four tighter ones, two in each field.
		float4 positionRadius, colorClearance, spot, attenuation;
		HIT_UINT reference, clearances0, clearances1, reserved;
	};

#ifdef __cplusplus
	static_assert(sizeof(HitInstance) == 36 && sizeof(HitPart) == 72 && sizeof(HitTexture) == 32 && sizeof(HitLight) == 80);
	static_assert(sizeof(HitPhysical) == sizeof(HitPhysicalParams) + 16);
}
#endif
#undef HIT_CONST
#undef HIT_UINT
#endif
