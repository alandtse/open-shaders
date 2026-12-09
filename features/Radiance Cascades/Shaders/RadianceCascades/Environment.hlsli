#ifndef RC_ENVIRONMENT_HLSLI
#define RC_ENVIRONMENT_HLSLI

#include "Common/Color.hlsli"
#include "Common/ColorManagement.hlsli"
#include "Common/Spherical Harmonics/SphericalHarmonics.hlsli"

#if defined(SKYLIGHTING)
#	define SKYLIGHTING_PROBE_REGISTER t13
#	define SKYLIGHTING_COVERAGE_REGISTER t22
#	define SKYLIGHTING_ZENITH_REGISTER t23
#	include "Common/SkylightingSampling.hlsli"
#endif

#if defined(IBL)
#	include "IBL/IBL.hlsli"
#endif

struct Environment
{
	sh2 visibility;
	float fade;
	bool skylit;
	bool ibl;
	sh2 envR;
	sh2 envG;
	sh2 envB;
	sh2 skyR;
	sh2 skyG;
	sh2 skyB;
	float3 iblRatio;
};

Environment LoadEnvironment(float3 positionMS, float3 normalWS)
{
	Environment e;
	e.visibility = 0;
	e.fade = 0;
	e.skylit = false;
	e.ibl = false;
	e.envR = e.envG = e.envB = 0;
	e.skyR = e.skyG = e.skyB = 0;
	e.iblRatio = 1;
#if defined(SKYLIGHTING)
	[branch] if ((EnvFlags & kEnvSkylighting) != 0 && !SharedData::InInterior)
	{
		e.visibility = Skylighting::Sample(positionMS, normalWS);
		e.fade = Skylighting::GetFadeOutFactor(positionMS);
		e.skylit = true;
	}
#endif
#if defined(IBL)
	[branch] if ((EnvFlags & kEnvIBL) != 0 && SharedData::iblSettings.EnableIBL != 0)
	{
		e.ibl = true;
		e.envR = ImageBasedLighting::EnvIBLTexture.Load(int3(0, 0, 0));
		e.envG = ImageBasedLighting::EnvIBLTexture.Load(int3(1, 0, 0));
		e.envB = ImageBasedLighting::EnvIBLTexture.Load(int3(2, 0, 0));
		e.skyR = ImageBasedLighting::SkyIBLTexture.Load(int3(0, 0, 0));
		e.skyG = ImageBasedLighting::SkyIBLTexture.Load(int3(1, 0, 0));
		e.skyB = ImageBasedLighting::SkyIBLTexture.Load(int3(2, 0, 0));
		if (SharedData::iblSettings.DALCMode < 2)
			e.iblRatio = ImageBasedLighting::GetIBLRatio();
	}
#endif
	return e;
}

float3 EnvironmentRadiance(Environment e, float3 d)
{
	float visibility = 1.0;
#if defined(SKYLIGHTING)
	if (e.skylit)
		visibility = Skylighting::EvaluateDiffuse(e.visibility, d, e.fade);
#endif
	const float3 ambient = Color::Ambient(max(0, SharedData::GetAmbient(d)));
	float3 radiance = ColorManagement::SceneToLinear(ambient) * visibility;
#if defined(IBL)
	if (e.ibl) {
		// Mirrors ImageBasedLighting::GetDiffuseIBLOccluded; the IBL SH is projected along -direction.
		float3 env = ambient * SharedData::iblSettings.DALCAmount;
		if (SharedData::iblSettings.DALCMode < 2)
			env = Color::Saturation(max(0, SphericalHarmonics::Unproject(e.envR, e.envG, e.envB, -d)), SharedData::iblSettings.EnvIBLSaturation) * SharedData::iblSettings.EnvIBLScale * e.iblRatio;
		float3 sky = 0;
		if (!SharedData::InInterior)
			sky = Color::Saturation(max(0, SphericalHarmonics::Unproject(e.skyR, e.skyG, e.skyB, -d)), SharedData::iblSettings.SkyIBLSaturation) * SharedData::iblSettings.SkyIBLScale;
		env = ColorManagement::SceneToLinear(env);
		sky = ColorManagement::SceneToLinear(sky);
		if (SharedData::iblSettings.DALCMode == 3)
			env *= visibility;
		radiance = env + sky * visibility;
	}
#endif
	return radiance;
}

#endif
