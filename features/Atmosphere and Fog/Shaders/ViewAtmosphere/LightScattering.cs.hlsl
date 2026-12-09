#define COMPUTESHADER
#define PS_LINEAR_SHADOW_SAMPLER
#include "Common/Random.hlsli"
#include "Common/ViewAtmosphere.hlsli"
#include "PhysicalSky/Common.hlsli"

SamplerState LinearSampler : register(s0);
SamplerComparisonState ShadowSampler : register(s1);
Texture3D<float4> MediumHistory : register(t0);
Texture2DArray<float4> DirectionalShadowMap : register(t1);
Texture2D<float4> MediumMsLut : register(t2);
RWTexture3D<float4> MediumSource : register(u0);
cbuffer MediumDispatch : register(b0)
{
	uint MediumLevel;
	uint3 MediumPadding;
};
#include "Common/ShadowSampling.hlsli"

float MediumVisibility(float3 position, uint eyeIndex, out float atmosphereVisibility, out float3 diffuseVisibility)
{
	float visibility = 1.0;
	if (ViewAtmosphere::Data[0].flags.z & 1u) {
		const DirectionalShadowLightData light = DirectionalShadowLights[0];
		const float depth = SharedData::GetScreenDepth(FrameBuffer::GetShadowDepth(position, eyeIndex));
		if (light.EndSplitDistances.y > 0.0 && depth < light.EndSplitDistances.y) {
			const uint cascade = depth >= light.EndSplitDistances.x ? 1u : 0u;
			const float3 posLS = mul(light.ShadowProj[cascade], float4(position + FrameBuffer::CameraPosAdjust[eyeIndex].xyz, 1)).xyz;
			if (all(posLS.xy >= 0.0) && all(posLS.xy <= 1.0)) {
				const float bias = SharedData::viewAtmosphereSettings.shadowBias;
				visibility *= dot(float4(DirectionalShadowMap.GatherRed(LinearSampler, float3(posLS.xy, cascade)) > posLS.z - bias), 0.25);
			}
		}
	}
#ifdef TERRAIN_SHADOWS
	if (ViewAtmosphere::Data[0].flags.z & 256u)
		visibility *= TerrainShadows::GetTerrainShadow(position + FrameBuffer::CameraPosAdjust[eyeIndex].xyz, LinearSampler);
#endif
	atmosphereVisibility = visibility;
	float layerShadow = 1.0;
#ifdef CLOUD_SHADOWS
	if ((ViewAtmosphere::Data[0].flags.z & 512u) && CloudShadows::IntersectCloudDist(position, SharedData::DirLightDirection.xyz) >= 0.0)
		layerShadow = CloudShadows::GetCloudShadowMult(position, LinearSampler);
#endif
	const float volumeShadow = PhysSky::SampleCloudTransmittance(position + FrameBuffer::CameraPosAdjust[eyeIndex].xyz, LinearSampler, true).x;
	const float2 remap = SharedData::physSkyData.cloudShadowRemapRange;
	// MS LUTs assume clear-sky illumination. Keep cloud transport on that source
	// beyond the direct-shadow box, including light scattered by the clouds.
	diffuseVisibility = atmosphereVisibility * PhysSky::Remap(layerShadow, remap.x, remap.y, 0, 1) * PhysSky::GetCloudDiffuseTransmittance(position + FrameBuffer::CameraPosAdjust[eyeIndex].xyz);
	atmosphereVisibility *= PhysSky::Remap(layerShadow, remap.x, remap.y, 0, 1) * PhysSky::Remap(volumeShadow, remap.x, remap.y, 0, 1);
	visibility *= layerShadow * (SharedData::physSkyData.directionalLightEnabled ? volumeShadow : 1.0);
	return saturate(visibility);
}

#ifdef EXP_HEIGHT_FOG
#	define VIEW_ATMOSPHERE_INJECTION
#	include "ExponentialHeightFog/VolumetricFogCommon.hlsli"
#	include "IBL/IBL.hlsli"
TextureCube<float3> MediumEnvironment : register(t31);
#	define SKYLIGHTING_PROBE_REGISTER t50
#	include "Skylighting/Skylighting.hlsli"
#	ifdef LIGHT_LIMIT_FIX
#		include "LightLimitFix/LightLimitFix.hlsli"
#	endif
#	define VolumetricFogGridSize ViewAtmosphere::Data[0].grids[MediumLevel].size.xyz
#	define VolumetricFogInvGridSize (1.0 / VolumetricFogGridSize)
#	define VolumetricFogHasDirectionalShadowMap ((ViewAtmosphere::Data[0].flags.z & 1u) != 0u)
#	define VolumetricFogHasIBL ((ViewAtmosphere::Data[0].flags.z & 4u) != 0u)
#	define VolumetricFogHasSkylighting ((ViewAtmosphere::Data[0].flags.z & 8u) != 0u)
#	define VolumetricFogHasLocalLights ((ViewAtmosphere::Data[0].flags.z & 32u) != 0u)
#	define VolumetricFogHasLocalShadows ((ViewAtmosphere::Data[0].flags.z & 64u) != 0u)
namespace ExponentialHeightFog
{
	float3 ComputeCellWorldPosition(uint3 coord, float3 offset, out uint eyeIndex, out float viewDepth)
	{
		const ViewAtmosphere::Grid grid = ViewAtmosphere::Data[0].grids[MediumLevel];
		eyeIndex = ViewAtmosphere::TexelEye(grid, coord).index;
		const float3 position = ViewAtmosphere::Position(grid, coord, offset);
		viewDepth = abs(mul(FrameBuffer::CameraView[eyeIndex], float4(position, 1)).z);
		return position;
	}
}
#	include "ExponentialHeightFog/VolumetricFogLighting.hlsli"

float4 AnalyticalFogSource(float3 position, float3 materialPosition, float visibility, uint eyeIndex)
{
	const SharedData::ExponentialHeightFogSettings fog = SharedData::exponentialHeightFogSettings;
	if (length(materialPosition) < fog.startDistance)
		return 0.0;
	const float height = materialPosition.z + FrameBuffer::CameraPosAdjust[eyeIndex].z;
	const float density = ExponentialHeightFog::GetAnalyticalFogDensity() * exp2(-fog.fogHeightFalloff * 0.001 * max(height - fog.fogHeight, 0.0)) +
	                      ExponentialHeightFog::GetAnalyticalFogDensity2() * exp2(-fog.fogHeightFalloff2 * 0.001 * max(height - fog.fogHeight2, 0.0));
	const float extinction = density * 0.48045301392;
	if (extinction <= 0.0)
		return 0.0;
	float3 color = ExponentialHeightFog::GetBaseInscatteringColor(length(position), Color::Fog(fog.vanillaFogNearColor.rgb));
	const float3 direction = normalize(position);
	const float3 cubeDirection = normalize(lerp(position, float3(0, 0, 1), saturate((fog.cubemapMipLevel + 1.0) / 9.0)));
	float3 environment = 0.0;
	if (!fog.useVanillaFogSettings && !SharedData::InInterior && fog.useSkyIBL && VolumetricFogHasIBL)
		environment = ImageBasedLighting::GetSkyIBLColor(cubeDirection);
	if (!fog.useVanillaFogSettings && SharedData::InInterior && fog.useDynamicCubemaps && (ViewAtmosphere::Data[0].flags.z & 1024u))
		environment = MediumEnvironment.SampleLevel(LinearSampler, cubeDirection, fog.cubemapMipLevel).rgb;
	color += Color::ApplyLinearSrgbTint(environment, fog.inscatteringTint.rgb) * fog.inscatteringTint.a;
	if (fog.useVanillaFogSettings)
		visibility *= fog.fogLightingInfluence;
	color += ComputeDirectionalLightColor(position, eyeIndex) * ExponentialHeightFog::HenyeyGreenstein(dot(GetFogLightDirection(), direction), fog.directionalInscatteringAnisotropy) * fog.directionalInscatteringMultiplier * visibility;
	return float4(max(ColorManagement::SceneToLinear(color), 0.0) * extinction, extinction);
}
#endif

float3 AtmosphereLight(uint lightIndex, float3 position, float3 direction, float3 lightDir, float3 color, float3 rayleigh, float3 mie, float directVisibility, float3 diffuseVisibility, uint eyeIndex)
{
	if (!any(color > 0.0) || dot(lightDir, lightDir) < 0.5 || !any(rayleigh + mie > 0.0))
		return 0.0;
	const float3 planet = PhysSky::GetMediumPlanetPosition(position);
	const float radius = length(planet);
	const float cosine = dot(direction, lightDir);
	const float3 tr = PhysSky::SampleAtmosphereLightTr(PhysSky::TexTrLut, LinearSampler, planet, lightDir, SharedData::physSkyData.diskAngularRadius[lightIndex]);
	const float3 ms = MediumMsLut.SampleLevel(LinearSampler, PhysSky::MsLutUv(radius, dot(planet / radius, lightDir)), 0).rgb;
	float fogTransmittance = 1.0;
#ifdef EXP_HEIGHT_FOG
	if (ViewAtmosphere::Data[0].flags.y != 0u)
		fogTransmittance = ExponentialHeightFog::EvaluateHeightFogLightTransmittance(position, FrameBuffer::CameraPosAdjust[eyeIndex].xyz, lightDir);
#endif
	return color * (directVisibility * fogTransmittance * tr * (rayleigh * PhysSky::DiskRayleigh(cosine, lightIndex) + mie * PhysSky::SampleDiskPhase(cosine, lightIndex).z) + diffuseVisibility * (rayleigh + mie) * ms);
}

[numthreads(8, 8, 4)] void main(uint3 coord : SV_DispatchThreadID) {
	const ViewAtmosphere::Parameters info = ViewAtmosphere::Data[0];
	const ViewAtmosphere::Grid grid = info.grids[MediumLevel];
	if (any(coord >= grid.size.xyz))
		return;
	const Stereo::EyeUV eye = ViewAtmosphere::TexelEye(grid, coord);
	const uint2 seed = Random::pcg2d(uint2(coord.x - eye.index * (grid.size.x >> 1), coord.y) + uint2(coord.z * 313u, MediumLevel * 997u));
	const float jitter = lerp(0.5, Random::R2Modified(SharedData::FrameCountAlwaysActive, seed / 4294967295.0).x, info.history.y);
	const float2 xyJitter = Random::R2Modified(SharedData::FrameCountAlwaysActive, seed.yx / 4294967295.0) - 0.5;
	float3 offset = float3(0.5 + xyJitter * info.history.z, jitter);
#if defined(EXP_HEIGHT_FOG) && defined(LIGHT_LIMIT_FIX) && defined(NATIVE_LLF)
	const bool nativeReceiver = MediumLevel == 0u && VolumetricFogHasLocalLights;
	if (nativeReceiver)
		offset = 0.5.xxx;
#else
	static const bool nativeReceiver = false;
#endif
	const float3 position = ViewAtmosphere::Position(grid, coord, offset);
	const float3 center = ViewAtmosphere::Position(grid, coord, 0.5);
	const float3 direction = normalize(position);
	float atmosphereVisibility;
	float3 diffuseVisibility;
	const float visibility = MediumVisibility(position, eye.index, atmosphereVisibility, diffuseVisibility);
	const SharedData::PhysSkyData sky = SharedData::physSkyData;
	float3 rayleigh, mie, extinction;
	PhysSky::GetMediumCoefficients(position, rayleigh, mie, extinction);
	float3 light = AtmosphereLight(0u, position, direction, sky.sunDir, sky.sunlightColor, rayleigh, mie, atmosphereVisibility, diffuseVisibility, eye.index);
	light += AtmosphereLight(1u, position, direction, sky.masserDir, sky.masserColor, rayleigh, mie, atmosphereVisibility, diffuseVisibility, eye.index);
	light += AtmosphereLight(2u, position, direction, sky.secundaDir, sky.secundaColor, rayleigh, mie, atmosphereVisibility, diffuseVisibility, eye.index);
	light *= sky.apLumMix;
	float fogExtinction = 0.0;
#ifdef EXP_HEIGHT_FOG
	if (info.flags.y != 0u) {
		float4 fog;
		if (SharedData::exponentialHeightFogSettings.volumetricFogEnabled) {
			fog = ComputeLightScattering(coord, offset, visibility, center);
			const float fade = saturate((length(center) - ExponentialHeightFog::GetVolumetricStartDistance()) /
										max(SharedData::exponentialHeightFogSettings.volumetricFogNearFadeInDistance, 1.0));
			fog *= fade;
		} else {
			fog = AnalyticalFogSource(position, center, visibility, eye.index);
		}
		fog *= 1000.0 / GAME_UNIT_TO_M;
		light += fog.rgb * ExponentialHeightFog::GetMediumFogFade();
		fogExtinction = fog.a;
	}
#endif
	float4 source = float4(max(light, 0.0), max(fogExtinction, 0.0));
	const float3 previous = center + FrameBuffer::CameraPosAdjust[eye.index].xyz - FrameBuffer::CameraPreviousPosAdjust[eye.index].xyz;
	const float4 clip = mul(FrameBuffer::CameraPreviousViewProjUnjittered[eye.index], float4(previous, 1));
	const float2 uv = clip.xy / max(clip.w, 1e-6) * float2(0.5, -0.5) + 0.5;
	const float previousDistance = length(previous);
	if (!nativeReceiver && info.history.x > 0.0 && SharedData::ResetHistory == 0u && clip.w > 0.0 && all(uv > 0.0) && all(uv < 1.0) && previousDistance >= grid.depth.x && previousDistance < grid.depth.y) {
		const float slice = ViewAtmosphere::SourceSlice(grid, previousDistance);
		const float3 historyUv = ViewAtmosphere::AtlasUv(grid, uv, clamp(slice, 0.0, float(grid.size.z - 1u)), eye.index);
		const float4 old = MediumHistory.SampleLevel(LinearSampler, historyUv, 0);
		const float extinctionChange = abs(old.a - source.a) / max(max(old.a, source.a), 1e-6);
		const float historyWeight = info.history.x * saturate(1.0 - extinctionChange * 4.0);
		if (all(isfinite(old)))
			source = lerp(source, old, historyWeight);
	}
	MediumSource[coord + grid.offset.xyz] = min(source, 65504.0);
}
