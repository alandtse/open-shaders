#ifndef FLOAT_BITS_HLSLI
#define FLOAT_BITS_HLSLI

namespace FloatBits
{
	static const uint FLOAT_EXPONENT_MASK = 0x7F800000u;

	/** @brief Classifies a value from its exponent bits, so no compiler's fast-math can fold the test away. */
	bool IsFinite(float value)
	{
		return (asuint(value) & FLOAT_EXPONENT_MASK) != FLOAT_EXPONENT_MASK;
	}

	/** @brief Classifies both components independently. */
	bool2 IsFinite(float2 value)
	{
		return bool2(IsFinite(value.x), IsFinite(value.y));
	}

	/** @brief Classifies all three components independently. */
	bool3 IsFinite(float3 value)
	{
		return bool3(IsFinite(value.xy), IsFinite(value.z));
	}

	/** @brief Classifies all four components independently. */
	bool4 IsFinite(float4 value)
	{
		return bool4(IsFinite(value.xy), IsFinite(value.zw));
	}
}

#endif  // FLOAT_BITS_HLSLI
