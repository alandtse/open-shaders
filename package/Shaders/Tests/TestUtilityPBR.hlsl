#define PSHADER
#define LIGHTING
#define TRUE_PBR
#include "/Shaders/Common/SharedData.hlsli"
// DXC rejects the unused PreExposure namespace alongside the SharedData field.
#define COMMON_PRE_EXPOSURE_HLSLI
#include "/Shaders/Common/Permutation.hlsli"

namespace Permutation
{
	static uint ExtraShaderDescriptor = 0;
}

namespace SharedData
{
	static LinearLightingSettings linearLightingSettings = (LinearLightingSettings)0;
	static CSUtilitySettings csUtilitySettings = (CSUtilitySettings)0;
}

#include "/Shaders/Common/Color.hlsli"
#include "/Test/STF/ShaderTestFramework.hlsli"

/// @tags color, utility, lighting, pbr
[numthreads(1, 1, 1)] void TestUtilityPBRNormalization() {
	Permutation::ExtraShaderDescriptor = Permutation::ExtraFlags::InWorld;
	SharedData::csUtilitySettings.directionalLightColor = float2(0.5, -0.5);
	SharedData::csUtilitySettings.pointLightColor = float2(0.5, -0.5);
	SharedData::csUtilitySettings.spotlightColor = float2(1.0, 0.0);
	SharedData::csUtilitySettings.directionalLightMult = 1.0;
	SharedData::csUtilitySettings.pointLightMult = 1.0;
	SharedData::csUtilitySettings.spotlightMult = 1.0;
	const float3 input = float3(0.05, 0.1, 0.3);
	float3 expected = Color::AdjustUtilityColor(input, float2(0.5, -0.5)) * Math::PI;
	ASSERT(IsTrue, all(abs(Color::DirectionalLight(input) - expected) < 0.000001));
	ASSERT(IsTrue, all(abs(Color::PointLight(input, false, Color::PointLightFlagSpot) - expected) < 0.000001));
}

	/// @tags color, utility, lighting, pbr
	[numthreads(1, 1, 1)] void TestMenuLighting()
{
	const float3 input = float3(0.05, 0.1, 0.3);
	const float2 adjustment = float2(0.5, -0.5);
	SharedData::csUtilitySettings.ambientLightColor = adjustment;
	SharedData::csUtilitySettings.directionalLightColor = adjustment;
	SharedData::csUtilitySettings.pointLightColor = adjustment;
	SharedData::csUtilitySettings.omnidirectionalBulbColor = adjustment;
	SharedData::csUtilitySettings.ambientLightMult = 4.0;
	SharedData::csUtilitySettings.directionalLightMult = 4.0;
	SharedData::csUtilitySettings.pointLightMult = 4.0;
	SharedData::csUtilitySettings.omnidirectionalBulbMult = 2.0;

	const uint draws[] = { 0, Permutation::ExtraFlags::MenuItem, Permutation::ExtraFlags::InWorld, Permutation::ExtraFlags::InReflection };
	for (uint i = 0; i < 4; ++i) {
		Permutation::ExtraShaderDescriptor = draws[i];
		const float3 expected = i < 2 ? input : Color::AdjustUtilityColor(input, adjustment) * 4.0;
		const float3 bulb = i < 2 ? input : Color::AdjustUtilityColor(input, float2(0.25, -1.0)) * 8.0;
		ASSERT(IsTrue, all(abs(Color::Ambient(input) - expected) < 0.00001));
		ASSERT(IsTrue, all(abs(Color::DirectionalLight(input) - expected * Math::PI) < 0.00001));
		ASSERT(IsTrue, all(abs(Color::PointLight(input, false, Color::PointLightFlagOmnidirectionalBulb) - bulb * Math::PI) < 0.00001));
	}
}

/// @tags color, utility, lighting, pbr
[numthreads(1, 1, 1)] void TestMenuLinearSpotlight() {
	SharedData::linearLightingSettings.enableLinearLighting = true;
	SharedData::csUtilitySettings.linearPointLightMult = 4.0;
	SharedData::csUtilitySettings.linearSpotlightMult = 2.0;
	SharedData::csUtilitySettings.linearPointLightColor = float2(1.0, -0.5);
	SharedData::csUtilitySettings.linearSpotlightColor = float2(0.5, 0.0);
	const float3 input = float3(0.05, 0.1, 0.3);
	Permutation::ExtraShaderDescriptor = Permutation::ExtraFlags::MenuItem;
	ASSERT(IsTrue, all(Color::PointLight(input, true, Color::PointLightFlagSpot) == Color::Light(input, true)));
	Permutation::ExtraShaderDescriptor = Permutation::ExtraFlags::InWorld;
	const float3 expected = Color::Light(input, true, float2(0.5, -0.5)) * 8.0;
	ASSERT(IsTrue, all(abs(Color::PointLight(input, true, Color::PointLightFlagSpot) - expected) < 0.00001));
}
