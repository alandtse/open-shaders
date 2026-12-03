#ifndef __SNOW_DEFORMATION_PACKED_SNOW_HLSLI__
#define __SNOW_DEFORMATION_PACKED_SNOW_HLSLI__

#include "Common/Math.hlsli"

/** Shading of snow pressed below its surface, shared by the domain shader that measures it and the lighting shader that applies it. */
namespace PackedSnow
{
	static const float FullDepth = 4.0;
	static const float3 AlbedoTint = float3(0.86, 0.89, 0.93);
	static const float RoughnessScale = 0.8;
	static const float ShininessScale = 1.3;
	static const float GroundWetness[8] = { 0.0, 1.0, 0.45, 0.2, 0.35, 0.15, 0.1, 0.0 };
	static const float GroundAlbedoScale = 0.72;
	static const float GroundRoughnessScale = 0.6;
	static const float GroundShininessScale = 1.6;

	// Penetration is relative to the local blanket, not the globally configured height.
	float BlanketPenetration(float raise, float displacement)
	{
		return raise > EPSILON_DIVISION ? saturate((raise - max(displacement, 0.0)) / raise) : 0.0;
	}

	// Keep a thin compacted surface at shallow depths; expose the base at the ground floor.
	float Reveal(float penetration)
	{
		return smoothstep(0.25, 1.0, penetration);
	}

	/** Packed amount from 0 to 1 for a surface offset from the unpressed snow, negative where pressed. */
	float Amount(float offset)
	{
		return saturate(-offset / FullDepth);
	}
}

#endif
