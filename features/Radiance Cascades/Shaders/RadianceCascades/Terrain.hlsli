// Far-layer heightmap rejection and bounce lighting. The spatial albedo cache is
// retained for RR and water; diffuse far lighting uses only the screen-wide average.
#ifndef RC_TERRAIN_HLSLI
#define RC_TERRAIN_HLSLI

#include "Common/ColorManagement.hlsli"
#include "Common/FrameBuffer.hlsli"
#include "TerrainShadows/TerrainShadows.hlsli"

#if defined(IBL)
#	include "IBL/IBL.hlsli"
#endif
#if defined(PHYSICAL_SKY)
#	include "Common/AtmosphereTransmittance.hlsli"
Texture2D<float4> RCSunTransmittance : register(t61);
#endif

float3 BounceAlbedo()
{
	float3 albedo = ColorManagement::SceneToLinear(FarBounce.xxx);
	[branch] if (MeasureAlbedo != 0)
	{
		const float4 screen = AlbedoMap.Load(int3(0, kAlbedoCells, 0));
		if (screen.a > 1e-4)
			albedo = screen.rgb;
	}
	return albedo;
}

// Terrain height at absolute world xy; far below everything outside the heightmap.
float TerrainHeightAt(float2 xyWS)
{
	const float2 uv = TerrainShadows::GetTerrainShadowUV(xyWS);
	if (any(uv <= 0) || any(uv >= 1))
		return -1e9;
	return lerp(TerrainHeightRange.x, TerrainHeightRange.y, TerrainHeight.SampleLevel(samplerLinearClamp, uv, 0));
}

float3 SunLight()
{
	float3 sun = Color::DirectionalLight(SharedData::DirLightColor.rgb, SharedData::linearLightingSettings.isDirLightLinear);
#if defined(PHYSICAL_SKY)
	[branch] if ((EnvFlags & 4u) != 0 && SharedData::physSkyData.enabled)
		sun *= AtmosphereTransmittance::SampleDirectional(RCSunTransmittance, samplerLinearClamp);
#endif
	return sun;
}

float3 SceneAmbient(float3 n, float3 positionMS)
{
	float3 ambient = Color::Ambient(max(0, SharedData::GetAmbient(n)));
#if defined(IBL)
	[branch] if ((EnvFlags & kEnvIBL) != 0 && SharedData::iblSettings.EnableIBL)
		ambient = ImageBasedLighting::GetDiffuseIBL(ambient, -n, positionMS);
#endif
	return ambient;
}

#endif
