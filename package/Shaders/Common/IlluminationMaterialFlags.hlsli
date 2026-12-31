#ifndef ILLUMINATION_MATERIAL_FLAGS_HLSLI
#define ILLUMINATION_MATERIAL_FLAGS_HLSLI

#ifdef __cplusplus
#	include <cstdint>
namespace DX12
{
#	define MATERIAL_FLAG inline constexpr std::uint32_t
#	define MATERIAL_FUNCTION constexpr
#else
#	define MATERIAL_FLAG static const uint
#	define MATERIAL_FUNCTION
#endif

	MATERIAL_FLAG kIlluminationIce = 1u << 12;
	MATERIAL_FLAG kIlluminationSnow = 1u << 13;
	MATERIAL_FLAG kIlluminationProjectedSnow = 1u << 14;
	MATERIAL_FLAG kIlluminationShoreWave = 1u << 15;
	MATERIAL_FLAG kIlluminationCurvedShore = 1u << 16;
	MATERIAL_FLAG kIlluminationWindow = 1u << 17;
	// A blended part keeps its opacity in alphaCutoff.
	MATERIAL_FLAG kIlluminationTranslucent = 1u << 18;
	MATERIAL_FLAG kIlluminationGlass = 1u << 19;
	MATERIAL_FLAG kIlluminationSelfLit = 1u << 20;
	MATERIAL_FLAG kIlluminationGlowing = 1u << 21;
	MATERIAL_FLAG kIlluminationFire = 1u << 22;
	MATERIAL_FLAG kIlluminationCandle = 1u << 23;
	MATERIAL_FLAG kIlluminationDryMask = 4u;
	MATERIAL_FLAG kIlluminationVegetationMask = 6u;
	MATERIAL_FLAG kIlluminationBloodMask = 8u;
	MATERIAL_FLAG kIlluminationExtendedMask = 10u;
	MATERIAL_FLAG kIlluminationExtendedBloodMask = 12u;
	MATERIAL_FLAG kIlluminationOwnedOffset = 16u;
	MATERIAL_FLAG kIlluminationMismatchOffset = 32u;
	MATERIAL_FLAG kIlluminationPhysicalDraw = 1u << 24;
	MATERIAL_FLAG kIlluminationPhysicalLayer = 1u << 25;
	// Only non-landscape permutations read this bit as an extended material.
	MATERIAL_FLAG kIlluminationExtendedDraw = kIlluminationPhysicalLayer;
	MATERIAL_FLAG kIlluminationPhysicalLayerMask = 63u * kIlluminationPhysicalLayer;
	// ExtraFeatureDescriptor uses bits 0-11 for other features and 25-30 for terrain layers.
	// Window and caster-only bits live exclusively in HitPart.flags.
	MATERIAL_FLAG kIlluminationOpaqueDraw = 1u << 17;
	MATERIAL_FLAG kIlluminationActorDraw = 1u << 31;
	// HitPart.flags preserves caster-only filtering independently of actor ownership.
	MATERIAL_FLAG kIlluminationActorPart = 1u << 0;
	MATERIAL_FLAG kIlluminationPhysicalPart = 1u << 1;
	MATERIAL_FLAG kIlluminationExtendedPart = 1u << 2;
	// A non-depth-writing actor part can block light, but cannot own a camera or bounce hit.
	MATERIAL_FLAG kIlluminationCasterOnly = 1u << 31;
	MATERIAL_FLAG kIlluminationOpacityScale = 255u;

	// Dry tags are exactly representable in R11G11B10. Reject intermediate values from blended layers.
	MATERIAL_FUNCTION bool IlluminationDirectOwned(float mask)
	{
		return mask == kIlluminationOwnedOffset + kIlluminationDryMask ||
		       mask == kIlluminationOwnedOffset + kIlluminationExtendedMask;
	}

	MATERIAL_FUNCTION bool IlluminationActorMismatch(float mask)
	{
		return mask >= kIlluminationMismatchOffset;
	}

#ifdef __cplusplus
}
#endif
#undef MATERIAL_FUNCTION
#undef MATERIAL_FLAG
#endif
