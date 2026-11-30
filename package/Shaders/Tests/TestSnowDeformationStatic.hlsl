#include "/Shaders/SnowDeformation/StaticSurface.hlsli"
#include "/Shaders/SnowDeformation/PackedSnow.hlsli"
#include "/Test/STF/ShaderTestFramework.hlsli"

/// @tags snow-deformation, static
[numthreads(1, 1, 1)] void TestStaticSnowPlaneResidual() {
    float3 basePosition = float3(10, 20, 30);
    float2 gradient = float2(0.5, -0.25);
    float3 slopePosition = basePosition + float3(4, 8, 0);
    ASSERT(AreEqual, SDPlaneResidual(basePosition, slopePosition, gradient), 0.0f);
    ASSERT(AreEqual, SDPlaneResidual(basePosition, slopePosition + float3(0, 0, 12), gradient), 12.0f);
    ASSERT(IsTrue, SDSurfaceDistance(float2(4, 0), gradient) > 4.0f);
}

/// @tags snow-deformation, static
[numthreads(1, 1, 1)] void TestStaticSnowTaper() {
    ASSERT(AreEqual, SDTaper(0.0f, 20.0f), 0.0f);
    ASSERT(AreEqual, SDTaper(30.0f, 20.0f), 1.0f);
    ASSERT(AreEqual, SDTaper(15.0f, 20.0f), 0.5f);
    ASSERT(IsTrue, SDTaper(15.0f, 40.0f) < SDTaper(15.0f, 20.0f));
    ASSERT(AreEqual, PackedSnow::BlanketPenetration(20.0f, 20.0f), 0.0f);
    ASSERT(AreEqual, PackedSnow::BlanketPenetration(20.0f, 0.0f), 1.0f);
}
