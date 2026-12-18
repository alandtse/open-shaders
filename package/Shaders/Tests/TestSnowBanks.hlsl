#include "/Shaders/SnowDeformation/BankSmoothing.hlsli"
#include "/Test/STF/ShaderTestFramework.hlsli"

/// @tags snow, transport
[numthreads(1, 1, 1)] void TestWindwardRounding() {
	rawSnow[0] = float2(18, .8);
	rawSnow[1] = float2(6, .8);
	shoulders[0] = 18;
	shoulders[1] = 6;
	rawMask[0] = 3;
	rawMask[1] = 2;
	float forward = roundPair(0, 0, 1, 1, 1, 2, 4);
	ASSERT(IsTrue, forward < 0 && forward >= -1);
	ASSERT(AreEqual, forward, -roundPair(1, 1, -1, -1, 2, 1, 4));
	ASSERT(AreEqual, roundPair(0, 0, 1, 1, 1, 2, 3), 0.f);
	rawSnow[1].y = .2;
	float weak = roundPair(0, 0, 1, 1, 1, 2, 4);
	ASSERT(IsTrue, weak > forward && weak < 0);
	rawSnow[1].y = 0;
	ASSERT(AreEqual, roundPair(0, 0, 1, 1, 1, 2, 4), 0.f);
	rawSnow[1].y = .8;
	rawMask[1] = 0;
	ASSERT(AreEqual, roundPair(0, 0, 1, 1, 1, 2, 4), 0.f);
	rawMask[1] = 2;
	shoulders[1] = 16;
	ASSERT(AreEqual, roundPair(0, 0, 1, 1, 1, 2, 4), 0.f);
}

	/// @tags snow, transport
	[numthreads(1, 1, 1)] void TestSnowBankSubdivision()
{
	for (int i = 0; i < 36; ++i) {
		mask[i] = 0;
		relief[i] = 0;
	}
	relief[12] = 16;
	mask[11] = 1;
	mask[12] = 4;
	mask[22] = 8;
	ASSERT(IsTrue, all(subdivide(11, 1) == 0));
	mask[12] = 2;
	float4 open = subdivide(11, 1);
	ASSERT(AreEqual, open.x, 1.5f);
	ASSERT(AreEqual, open.y, 8.f);
	ASSERT(AreEqual, open.w, 4.f);
	mask[11] = 4;
	mask[21] = 8;
	relief[21] = 16;
	ASSERT(AreEqual, subdivide(11, 1).z, 8.f);
	mask[21] = 0;
	ASSERT(IsTrue, all(subdivide(11, 1) == 0));
}
