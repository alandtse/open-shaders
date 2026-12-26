#ifndef __MATH_DEPENDENCY_HLSL__
#define __MATH_DEPENDENCY_HLSL__

#define EPSILON_SSS_ALBEDO 1e-3f    // For albedo clamping in SSS calculations
#define EPSILON_SKIN_ALBEDO 0.001f  // Minimum per-channel skin base color to prevent SSS division explosion
#define EPSILON_DOT_CLAMP 1e-5f     // For dot product clamping
#define EPSILON_DEPTH_SKY 1e-5f     // Depth threshold for sky/unrendered pixel detection (raw reversed-Z near zero)
#define EPSILON_DIVISION 1e-6f      // For division to avoid division by zero
#define EPSILON_GLINTS 1e-8f        // For glints calculations
#define EPSILON_WEIGHT_SUM 1e-10f   // For weight normalization
#define EPSILON_LENGTH_SQ 1e-20f    // Minimum dot(v,v) before rsqrt to avoid inf on degenerate vectors

#define EPSILON_DIVISION_COARSE 1e-4f       // For division by positive physical magnitudes (depth, radius, time, gravity)
#define EPSILON_DIVISION_FINE 1e-8f         // For inversion or normalization by squared lengths, depth deltas or clip w that can be near zero
#define EPSILON_LENGTH_SQ_DEGENERATE 1e-6f  // Minimum squared length of a direction, normal or motion vector before normalizing
#define EPSILON_LENGTH_SQ_INVERSE 1e-12f    // Minimum squared length before it is inverted or normalized
#define EPSILON_LIFETIME 1e-4f              // Minimum positive particle lifetime
#define EPSILON_SWEEP_DISTANCE 1e-5f        // Minimum sweep travel, approach or distance change for a contact
#define EPSILON_COLLISION_TIE 1e-4f         // Minimum difference between two contact times before the earlier one wins
#define EPSILON_AGE_WEIGHT_LIFETIME 1e-3f   // Minimum particle lifetime before the age weight scales by its inverse
#define EPSILON_DEPTH_RANGE_DIVISION 1e-5f  // For radial-depth range normalization denominators
#define EPSILON_SPEED 1e-5f                 // Minimum speed before a velocity is normalized to a direction
#define EPSILON_FLUID_WEIGHT 1e-5f          // Minimum fluid cell weight before its velocity is divided out
#define EPSILON_PROJECTION_DIVISION 1e-5f   // For projection-scale denominators in debug geometry
#define EPSILON_LOG_INPUT 1e-7f             // Minimum uniform sample before log
#define EPSILON_DEPTH_FAR_PLANE 1e-7f       // Captured depth this close to 1 hit nothing
#define EPSILON_CONTACT_THICKNESS 0.01f     // Minimum particle contact radius and footprint, in game units
#define EPSILON_CONTACT_PLANE 0.05f         // Distance from a surface plane still counted as touching, in game units
#define EPSILON_EXTINCTION 1e-5f            // Smoke extinction per game unit below which a voxel is empty
#define EPSILON_VISIBLE_ALPHA 0.002f        // Opacity below which an overlay pixel cannot be seen

#define EPSILON_LIFETIME_COARSE 0.001f             // Minimum particle or splat lifetime before age/lifetime division
#define EPSILON_DIVISION_COARSEST 0.001f           // For division by positive physical magnitudes that need a larger floor than EPSILON_DIVISION_COARSE
#define EPSILON_LENGTH_SQ_DEGENERATE_COARSE 1e-5f  // Coarser minimum squared length before normalizing a low-precision direction
#define EPSILON_MAPPING_SCALE 1e-9f                // Minimum ripple mapping scale before division
#define EPSILON_SCALE_RECIPROCAL 1e-20f            // Minimum coating scale before its reciprocal

#define DEPTH_SKY_SENTINEL 999999.0f  // Linearized depth sentinel for sky/unmapped pixels (beyond any real geometry)

// GetWaterData returns .w = INT_MIN (~-2.147e9) when the tile is out of the 5x5 grid.
// Use this threshold to test for "no water body present": waterHeight > WATER_HEIGHT_NO_TILE_SENTINEL.
#define WATER_HEIGHT_NO_TILE_SENTINEL -1e9f

namespace Math
{
	static const float4x4 IdentityMatrix = {
		{ 1, 0, 0, 0 },
		{ 0, 1, 0, 0 },
		{ 0, 0, 1, 0 },
		{ 0, 0, 0, 1 }
	};

	static const float PI = 3.1415926535897932384626433832795f;  // PI
	static const float HALF_PI = PI * 0.5f;                      // PI / 2
	static const float TAU = PI * 2.0f;                          // PI * 2
	static const float INV_PI = 1.0f / PI;                       // 1 / PI

	float GetFinalDepth(float a_depth, float a_nearPlane, float a_farPlane)
	{
		return (2.0f * a_nearPlane * a_farPlane) / ((a_farPlane + a_nearPlane) - (a_depth * 2.0f - 1.0f) * (a_farPlane - a_nearPlane));
	}

	// pow() NaNs on a negative base; use when base is non-negative by construction
	// except for FP rounding noise.
	float SafePow(float base, float exponent)
	{
		return pow(abs(base), exponent);
	}

	/** @brief Interpolates angles in radians along the shortest arc, wrapping to [0, TAU). */
	float LerpAngle(float angle, float target, float weight)
	{
		float difference = target - angle;
		difference -= TAU * round(difference * (1.0f / TAU));
		float turned = angle + difference * weight;
		return turned - TAU * floor(turned * (1.0f / TAU));
	}

	/** @brief The pixel's slot in its 2x2 quad, 0 or 1 per axis. @param pixelPos SV_Position.xy. */
	float2 QuadPixel(float2 pixelPos)
	{
		return float2(uint2(pixelPos) & 1u);
	}

	// Shared quad corners keep hashed offsets out of implicit texture gradients.
	/**
	 * @brief Value of the quad's top-left pixel, read through fine derivatives (SM5 has no QuadReadLaneAt).
	 * Exact for integer-valued input, so every pixel of the quad gets the same bits. Needs uniform control flow.
	 */
	float4 QuadReadTopLeft(float4 v, float2 quadPixel)
	{
		v -= quadPixel.x * ddx_fine(v);
		return v - quadPixel.y * ddy_fine(v);
	}

	/** @copydoc QuadReadTopLeft(float4, float2) */
	float2 QuadReadTopLeft(float2 v, float2 quadPixel)
	{
		v -= quadPixel.x * ddx_fine(v);
		return v - quadPixel.y * ddy_fine(v);
	}

	/// @brief Rebuild blue for a two-channel (BC5 UNORM) tangent-space normal map sample
	/// @param rawNormal Raw 0..1 normal map sample, before any layer blend or unpack
	/// @return The sample with blue rebuilt from red and green when blue is exactly 0, otherwise unchanged
	/// @note BC5 samples with blue = 0 at every mip and under any filter, and no outward tangent-space normal
	/// encodes it (z >= 0 means blue >= 0.5). Not for model-space normals, which can legitimately encode
	/// blue = 0. BC5 SNORM is not supported: its red and green are already signed.
	float3 ReconstructTwoChannelNormal(float3 rawNormal)
	{
		float2 xy = rawNormal.xy * 2.0f - 1.0f;
		float z = sqrt(saturate(1.0f - dot(xy, xy)));
		return rawNormal.z == 0.0f ? float3(rawNormal.xy, z * 0.5f + 0.5f) : rawNormal;
	}
}

#endif  //__MATH_DEPENDENCY_HLSL__
