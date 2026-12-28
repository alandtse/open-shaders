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
#else
#	define DIRECT_UINT static const uint
#	define DIRECT_FLOAT static const float
#endif
	DIRECT_UINT kDirectVolumeSide = 96u;
	DIRECT_UINT kDirectVolumeCascades = 2u;
	// The lit fraction comes first, then the colour of the sun that arrives.
	DIRECT_UINT kDirectVolumeSunSlice = kDirectVolumeSide * kDirectVolumeCascades;
	DIRECT_UINT kDirectVolumeOriginSlice = kDirectVolumeSunSlice * 2u;
	DIRECT_UINT kDirectVolumeSlices = kDirectVolumeOriginSlice + 1u;
	// Half floats hold integers exactly only up to 2048, so a cell origin is stored in two parts.
	DIRECT_UINT kDirectOriginRadix = 1024u;
	// Options texel of the origin slice: X micro-shadow strength, Y sun tint enabled, Z unshadowed fill.
	DIRECT_UINT kDirectOptionsTexel = kDirectVolumeCascades * 2u;
	DIRECT_FLOAT kDirectVolumeCellNear = 24.0f;
	DIRECT_FLOAT kDirectVolumeCellFar = 80.0f;
	DIRECT_UINT kDirectScreenVisibilitySlice = 0u;
	// X holds the receiver distance and YZW the tint of the sun.
	DIRECT_UINT kDirectScreenDistanceSlice = 1u;
	DIRECT_UINT kDirectScreenSlices = 2u;

	DIRECT_UINT kDirectScratchLayer = 0u;
	DIRECT_UINT kDirectScratchLayers = 2u;
	DIRECT_UINT kDirectSignalLayer = 2u;
	DIRECT_UINT kDirectGuideLayer = 4u;
	// Unshadowed lamp light of each guide layer.
	DIRECT_UINT kDirectLampLayer = 6u;
	DIRECT_UINT kDirectWorkLayers = 8u;
	// Cone scale that marks a glowing surface. Its axis is the side a flat one faces.
	DIRECT_FLOAT kDirectGlowCone = -2.0f;
	// Keeps a glowing body from shadowing its own light.
	DIRECT_FLOAT kDirectGlowClearance = 8.0f;
	// Marks a carried lamp. Must exceed every caster clearance.
	DIRECT_FLOAT kDirectCarriedLamp = 4096.0f;
	// The sun colour follows the scratch and signal layers.
	DIRECT_UINT kDirectSunLayers = kDirectGuideLayer;
	DIRECT_UINT kDirectMaxSamples = 4u;
	DIRECT_UINT kDirectVolumeGroups = 12u;
#undef DIRECT_UINT
#undef DIRECT_FLOAT
#ifdef __cplusplus
}
#endif
#endif
