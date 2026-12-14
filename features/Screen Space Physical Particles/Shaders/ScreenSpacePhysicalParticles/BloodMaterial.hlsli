#ifndef PHYSICAL_BLOOD_MATERIAL_INCLUDED
#define PHYSICAL_BLOOD_MATERIAL_INCLUDED
#include "ScreenSpacePhysicalParticles/ColorCompat.hlsli"

// albedo is authored sRGB.
float3 PhysicalBloodColor(float3 albedo)
{
#if defined(TRUE_PBR)
	albedo = SSPPColor::LinearSRGBToWorking(Color::DecodeSRGB(albedo));
#else
	albedo = ColorManagement::SRGBToWorking(albedo);
#endif
	return Color::Albedo(albedo);
}
float PhysicalBloodRoughness(float dry) { return lerp(.45, .72, saturate(dry)); }
static const float3 PhysicalBloodF0 = .025f.xxx;
#endif
