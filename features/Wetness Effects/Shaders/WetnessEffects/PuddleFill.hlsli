#ifndef WETNESS_PUDDLE_FILL_HLSLI
#define WETNESS_PUDDLE_FILL_HLSLI

namespace WetnessEffects
{
	static const float kShallowPuddleDepth = 0.016;
	static const float kShallowFillPenalty = 0.012;

	/// Low fill keeps water in the deepest parts of the existing puddle pattern.
	float ResolveWeatherPuddles(float dampSurface, float fullPuddle, float fill, float threshold)
	{
		const float shallowDepth = (fullPuddle - threshold) * fill - kShallowFillPenalty * (1.0 - fill);
		const float puddleBlend = saturate(shallowDepth / kShallowPuddleDepth);
		return lerp(dampSurface, max(dampSurface, threshold + shallowDepth), puddleBlend);
	}
}

#endif
