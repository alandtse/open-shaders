#ifndef DIRECT_LIGHTING_ABI_HLSLI
#define DIRECT_LIGHTING_ABI_HLSLI

#define DIRECT_LIGHTING_SCREEN_SLOT 100
#define DIRECT_LIGHTING_VOLUME_SLOT 101

#ifdef __cplusplus
#	include <cstdint>
namespace DX12Native
{
#	define DIRECT_UINT inline constexpr uint32_t
#	define DIRECT_FLOAT inline constexpr float
#	define DIRECT_FUNCTION constexpr
#	define DIRECT_INDEX uint32_t
#else
#	define DIRECT_UINT static const uint
#	define DIRECT_FLOAT static const float
#	define DIRECT_FUNCTION
#	define DIRECT_INDEX uint
#endif
	DIRECT_UINT kDirectVolumeSide = 96u;
	DIRECT_UINT kDirectUnshadowedSlices = 2u;
	DIRECT_UINT kDirectVolumeCascades = 3u;
	// The lit fraction comes first, then the colour of the sun that arrives.
	DIRECT_UINT kDirectVolumeSunSlice = kDirectVolumeSide * kDirectVolumeCascades;
	DIRECT_UINT kDirectVolumeOriginSlice = kDirectVolumeSunSlice * 2u;
	DIRECT_UINT kDirectVolumeSlices = kDirectVolumeOriginSlice + 1u;
	// Half floats hold integers exactly only up to 2048, so a cell origin is stored in two parts.
	DIRECT_UINT kDirectOriginRadix = 1024u;
	// Options texel of the origin slice: X micro-shadow strength, Y sun tint enabled, Z unshadowed fill, W distant sun visibility.
	DIRECT_UINT kDirectOptionsTexel = kDirectVolumeCascades * 2u;
	/** @brief Cell size of a volume cascade in game units, finest first. */
	DIRECT_FUNCTION float DirectVolumeCell(DIRECT_INDEX cascade)
	{
		return cascade == 0u ? 8.0f : cascade == 1u ? 24.0f :
		                                              80.0f;
	}
	DIRECT_UINT kDirectScreenVisibilitySlice = 0u;
	// X indicates a hit, Y holds current primary ownership, ZW omit the tint's unit channel.
	// ReceiverDepth retains the full radial distance independently of the visibility filter.
	DIRECT_UINT kDirectPhysicalOwner = 1u;
	DIRECT_UINT kDirectExtendedOwner = 2u;
	DIRECT_UINT kDirectActorPart = 4u;
	DIRECT_UINT kDirectKnownPart = 8u;
	DIRECT_UINT kDirectScreenDistanceSlice = 1u;
	DIRECT_UINT kDirectScreenSlices = 2u;
	DIRECT_FLOAT kDirectTintTag = 1.0f;
	DIRECT_UINT kDeferredFixture = 0xffffffffu;
	DIRECT_FLOAT kDirectProbeReach = 1024.0f;

	DIRECT_UINT kDirectScratchLayer = 0u;
	DIRECT_UINT kDirectScratchLayers = 2u;
	DIRECT_UINT kDirectSecondScratch = kDirectScratchLayer + 1u;
	DIRECT_UINT kDirectSignalLayer = 2u;
	DIRECT_UINT kDirectGuideLayer = 4u;
	DIRECT_UINT kDirectWorkLayers = kDirectGuideLayer + 2u;
	// Cone scale that marks a glowing surface. Its axis is the side a flat one faces.
	DIRECT_FLOAT kDirectGlowCone = -2.0f;
	// Keeps a glowing body from shadowing its own light.
	DIRECT_FLOAT kDirectGlowClearance = 8.0f;
	// Caster clearance of a lamp without shadows, and of a spotlight whose cone is unknown.
	DIRECT_FLOAT kDirectNoShadow = -1.0f;
	DIRECT_FLOAT kDirectUntraceable = -2.0f;
	// Lamp clearances are stored as 16-bit multiples of this fraction of a game unit.
	DIRECT_FLOAT kDirectClearanceSteps = 8.0f;
	// Which acceleration structures hold glass that tints light.
	DIRECT_UINT kDirectStaticGlass = 1u;
	DIRECT_UINT kDirectMovingGlass = 2u;
	// Marks a carried lamp. Must exceed every caster clearance.
	DIRECT_FLOAT kDirectCarriedLamp = 4096.0f;
	// The sun colour follows the scratch and signal layers. The light that moving objects block repeats them.
	DIRECT_UINT kDirectBlockedLayer = kDirectGuideLayer;
	DIRECT_UINT kDirectLampLayer = kDirectBlockedLayer * 2u;
	DIRECT_UINT kDirectPackedLayers = kDirectLampLayer + 2u;
	DIRECT_UINT kDirectMaxSamples = 4u;
	DIRECT_UINT kDirectVolumeGroups = 12u;
	DIRECT_UINT kDirectVolumePhases = 8u;
#undef DIRECT_UINT
#undef DIRECT_FLOAT
#undef DIRECT_FUNCTION
#undef DIRECT_INDEX
#ifdef __cplusplus
}
#endif
#endif
