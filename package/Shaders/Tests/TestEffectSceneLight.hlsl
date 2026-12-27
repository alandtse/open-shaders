#define COMPUTESHADER
#include "/Shaders/Common/SharedData.hlsli"

// Namespace statics let the GPU tests supply settings without binding the game's constant buffers.
namespace SharedData
{
	static LinearLightingSettings linearLightingSettings = (LinearLightingSettings)0;
	static CSUtilitySettings csUtilitySettings = (CSUtilitySettings)0;
}

SamplerState LinearSampler;
#include "/Shaders/Common/EffectSceneLight.hlsli"
#include "/Test/STF/ShaderTestFramework.hlsli"

static const float Tolerance = 1e-5;

void UseDefaultSettings()
{
	SharedData::csUtilitySettings.effectBrightness = 1.0;
	SharedData::csUtilitySettings.effectLightingMult = 1.0;
	SharedData::csUtilitySettings.effectColor = float2(1.0, 0.0);
	SharedData::csUtilitySettings.sceneColor = float2(1.0, 0.0);
	SharedData::csUtilitySettings.effectLightingColor = float2(1.0, 0.0);
}

/// @tags effect, lighting
[numthreads(1, 1, 1)] void TestSelfLitAmountSeparatesAshFromFlames() {
	ASSERT(AreEqual, EffectSceneLight::GetSelfLitAmount(float3(0.45, 0.3, 0.2)), 0.0);
	ASSERT(AreEqual, EffectSceneLight::GetSelfLitAmount(float3(1.6, 0.9, 0.3)), 1.0);
	const float ember = EffectSceneLight::GetSelfLitAmount(float3(0.73, 0.3, 0.1));
	ASSERT(IsTrue, ember > 0.0 && ember < 1.0);
}

	/// @tags effect, lighting
	[numthreads(1, 1, 1)] void TestAmbientModeFollowsSunAndShadow()
{
	UseDefaultSettings();
	const float3 material = float3(1.5, 0.8, 0.3);
	const float3 sun = 2.0;
	const float3 ambient = 0.5;
	const float3 lit = EffectSceneLight::Shade(material, 0.0, sun, ambient, 1.0, true, false, true);
	const float3 shadowed = EffectSceneLight::Shade(material, 0.0, sun, ambient, 0.0, true, false, true);
	ASSERT(IsTrue, all(abs(lit - material * (sun + ambient)) < Tolerance));
	ASSERT(IsTrue, all(abs(shadowed - material * ambient) < Tolerance));
}

/// @tags effect, lighting
[numthreads(1, 1, 1)] void TestTintAppliesOnlyTheInfluencedShare() {
	UseDefaultSettings();
	const float3 material = float3(1.5, 0.8, 0.3);
	const float3 owner = 0.5;
	ASSERT(IsTrue, all(abs(EffectSceneLight::Tint(material, owner, 0.0) - material) < Tolerance));
	ASSERT(IsTrue, all(abs(EffectSceneLight::Tint(material, owner, 1.0) - material * owner) < Tolerance));
}
