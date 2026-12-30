#ifndef ILLUMINATION_PHYSICAL_HLSLI
#define ILLUMINATION_PHYSICAL_HLSLI

#ifdef __cplusplus
namespace DX12Native
{
#	define PHYSICAL_CONST inline constexpr uint32_t
#	define PHYSICAL_UINT uint32_t
#else
#	define PHYSICAL_CONST static const uint
#	define PHYSICAL_UINT uint
#endif
	PHYSICAL_CONST kPhysicalLayerCount = 8u;
	PHYSICAL_CONST kPhysicalSubsurface = 1u << 0u;
	PHYSICAL_CONST kPhysicalCoat = 1u << 1u;
	PHYSICAL_CONST kPhysicalColoredCoat = 1u << 2u;
	PHYSICAL_CONST kPhysicalInterlayer = 1u << 3u;
	PHYSICAL_CONST kPhysicalCoatNormal = 1u << 4u;
	PHYSICAL_CONST kPhysicalFuzz = 1u << 5u;
	PHYSICAL_CONST kPhysicalHair = 1u << 6u;
	PHYSICAL_CONST kPhysicalFoliage = 1u << 7u;
	PHYSICAL_CONST kPhysicalThin = 1u << 8u;
	PHYSICAL_CONST kPhysicalGlint = 1u << 9u;
	PHYSICAL_CONST kPhysicalFuzzMap = 1u << 10u;
	PHYSICAL_CONST kPhysicalProjected = 1u << 11u;
	PHYSICAL_CONST kPhysicalProjectedGlint = 1u << 12u;
	PHYSICAL_CONST kPhysicalClampU = 1u << 13u;
	PHYSICAL_CONST kPhysicalClampV = 1u << 14u;
	PHYSICAL_CONST kPhysicalVertexColor = 1u << 15u;
	PHYSICAL_CONST kPhysicalVertexAlpha = 1u << 16u;
	PHYSICAL_CONST kPhysicalModelNormal = 1u << 17u;
	PHYSICAL_CONST kPhysicalDecal = 1u << 18u;
	PHYSICAL_CONST kPhysicalSkin = 1u << 19u;
	PHYSICAL_CONST kPhysicalMarked = 1u << 20u;
	// Unmarked meshes use slot 3 red or slot 5 alpha as height. Only the shader can validate a complex mask.
	PHYSICAL_CONST kPhysicalParallax = 1u << 21u;
	PHYSICAL_CONST kPhysicalComplex = 1u << 22u;

	// Each pair stores two half floats, first in the low word. Coat and subsurface share the layer colour.
	struct HitPhysicalParams
	{
		PHYSICAL_UINT flags, heightOffset, layerRG, layerBStrength;
		PHYSICAL_UINT coatRoughnessSpecular, balanceFront, backRoughness, fuzzRG;
		PHYSICAL_UINT fuzzBWeight, fuzzRoughness, glintScaleDensity, glintRoughnessRandom;
		PHYSICAL_UINT projectedRG, projectedBRoughness, projectedSpecular, projectedGlintScaleDensity;
		PHYSICAL_UINT projectedGlintRoughnessRandom, projectionXY, projectionZFalloff, projectionScaleThreshold;
#ifdef __cplusplus
		bool operator==(const HitPhysicalParams&) const = default;
#endif
	};

#ifdef __cplusplus
	static_assert(sizeof(HitPhysicalParams) == 80);
}
#endif
#undef PHYSICAL_CONST
#undef PHYSICAL_UINT
#endif
