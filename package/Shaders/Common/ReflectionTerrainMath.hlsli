#ifndef REFLECTION_TERRAIN_MATH_HLSLI
#define REFLECTION_TERRAIN_MATH_HLSLI

// Minimum of the quadratic through samples at 0, 0.5 and 1; the
// caller checks the endpoint separately for non-convex profiles.
float ReflectionGapMinimumFraction(float a, float b, float c)
{
	float q = 2 * (a + c - 2 * b), l = c - a - q;
	return q > 1e-5 ? saturate(-l / (2 * q)) : 1.0;
}
#endif
