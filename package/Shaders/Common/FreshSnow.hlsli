#ifndef __FRESH_SNOW_HLSLI__
#define __FRESH_SNOW_HLSLI__

namespace FreshSnow
{
	/** @brief How well falling snow holds on the ground, from 1 near the seasonal snow line to 0 at reach units below it. */
	float Hold(float altitudeSnow, float reach, float blendSmoothness)
	{
		return saturate(altitudeSnow + reach / blendSmoothness);
	}
}

#endif
