// HLSL Unit Tests for Common/FloatBits.hlsli
#include "/Shaders/Common/FloatBits.hlsli"
#include "/Test/STF/ShaderTestFramework.hlsli"

static const uint kFloatSignBit = 1u << 31u;

/// @tags math, finite
/// Signed zero, subnormals and finite extremes remain valid
[numthreads(1, 1, 1)] void TestFiniteIncludesFloatingPointBoundaries() {
	ASSERT(IsTrue, FloatBits::IsFinite(0.0));
	ASSERT(IsTrue, FloatBits::IsFinite(asfloat(kFloatSignBit)));
	ASSERT(IsTrue, all(FloatBits::IsFinite(asfloat(uint4(0x00000001u, kFloatSignBit | 0x00000001u, 0x007FFFFFu, 0x00800000u)))));
	ASSERT(IsTrue, all(FloatBits::IsFinite(asfloat(uint2(0x7F7FFFFFu, kFloatSignBit | 0x7F7FFFFFu)))));
}

	/// @tags math, finite
	/// Both infinities and signed quiet or signalling NaNs are rejected
	[numthreads(1, 1, 1)] void TestFiniteRejectsInfinityAndNan()
{
	ASSERT(IsTrue, !FloatBits::IsFinite(asfloat(0x7F800000u)));
	ASSERT(IsTrue, !FloatBits::IsFinite(asfloat(kFloatSignBit | 0x7F800000u)));
	ASSERT(IsTrue, all(!FloatBits::IsFinite(asfloat(uint4(0x7FC00000u, kFloatSignBit | 0x7FC00000u, 0x7F800001u, kFloatSignBit | 0x7F800001u)))));
}

/// @tags math, finite
/// Mixed vectors retain per-component validity
[numthreads(1, 1, 1)] void TestFiniteClassifiesVectorComponents() {
	ASSERT(IsTrue, all(FloatBits::IsFinite(asfloat(uint2(0x7FC00000u, kFloatSignBit | 0x3F800000u))) == bool2(false, true)));
	ASSERT(IsTrue, all(FloatBits::IsFinite(asfloat(uint3(0x3F800000u, 0x7F800000u, 0x7FC00000u))) == bool3(true, false, false)));
	ASSERT(IsTrue, all(FloatBits::IsFinite(asfloat(uint4(0x00000000u, kFloatSignBit | 0x7F800000u, kFloatSignBit, 0x7F7FFFFFu))) == bool4(true, false, true, true)));
}
