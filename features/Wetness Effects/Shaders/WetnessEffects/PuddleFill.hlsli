#ifndef WETNESS_PUDDLE_FILL_HLSLI
#define WETNESS_PUDDLE_FILL_HLSLI

namespace WetnessEffects
{
	/// Low fill keeps water in the deepest parts of the existing puddle pattern.
	float ResolveWeatherPuddles(float dampSurface, float fullPuddle, float fill, float threshold)
	{
		const float shallowDepth = (fullPuddle - threshold) * fill - 0.016 * (1.0 - fill);
		return shallowDepth > 0.0 ? max(dampSurface, threshold + shallowDepth) : dampSurface;
	}
}

#endif
