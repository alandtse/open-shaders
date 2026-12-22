#ifndef __PHASE_FUNCTIONS_HLSLI__
#define __PHASE_FUNCTIONS_HLSLI__

#include "Common/Math.hlsli"

namespace PhaseFunctions
{
	/**
	 * @brief Henyey-Greenstein phase function, normalized over the sphere.
	 * @param cosTheta Cosine between the view ray and the direction towards the light; 1 looks into the light.
	 * @param g Anisotropy; positive values scatter forward.
	 */
	float HenyeyGreenstein(float cosTheta, float g)
	{
		float g2 = g * g;
		float denom = 1.0f + g2 - 2.0f * g * cosTheta;
		return (1.0f - g2) / (4.0f * Math::PI * pow(max(denom, EPSILON_DOT_CLAMP), 1.5f));
	}
}

#endif
