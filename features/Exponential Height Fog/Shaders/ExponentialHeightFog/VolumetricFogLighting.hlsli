#ifndef VOLUMETRIC_FOG_LIGHTING_HLSLI
#define VOLUMETRIC_FOG_LIGHTING_HLSLI

#ifndef VIEW_ATMOSPHERE_INJECTION
float SampleDirectionalShadowPCF(float3 positionLS, uint cascadeIndex)
{
	uint shadowWidth;
	uint shadowHeight;
	uint shadowSlices;
	DirectionalShadowMap.GetDimensions(shadowWidth, shadowHeight, shadowSlices);
	if (cascadeIndex >= shadowSlices)
		return 1.0f;

	float2 texelSize = rcp(float2(max(shadowWidth, 1), max(shadowHeight, 1)));
	float compareDepth = positionLS.z - SharedData::viewAtmosphereSettings.shadowBias;

	float2 uvMin = texelSize * 1.5f;
	float2 uvMax = 1.0f.xx - uvMin;
	if (any(positionLS.xy < uvMin) || any(positionLS.xy > uvMax))
		return DirectionalShadowMap.SampleCmpLevelZero(ShadowSampler, float3(saturate(positionLS.xy), cascadeIndex), compareDepth).x;

	float center = DirectionalShadowMap.SampleCmpLevelZero(ShadowSampler, float3(positionLS.xy, cascadeIndex), compareDepth).x;
	float cross =
		DirectionalShadowMap.SampleCmpLevelZero(ShadowSampler, float3(positionLS.xy + float2(texelSize.x, 0.0f), cascadeIndex), compareDepth).x +
		DirectionalShadowMap.SampleCmpLevelZero(ShadowSampler, float3(positionLS.xy - float2(texelSize.x, 0.0f), cascadeIndex), compareDepth).x +
		DirectionalShadowMap.SampleCmpLevelZero(ShadowSampler, float3(positionLS.xy + float2(0.0f, texelSize.y), cascadeIndex), compareDepth).x +
		DirectionalShadowMap.SampleCmpLevelZero(ShadowSampler, float3(positionLS.xy - float2(0.0f, texelSize.y), cascadeIndex), compareDepth).x;

	return (center * 4.0f + cross) * rcp(8.0f);
}

float SampleDirectionalShadow(float3 positionWS, uint eyeIndex)
{
	[branch] if (ShadowSampling::HasDirectionalShadows() && DirectLighting::IsActive())
		return DirectLighting::SampleVolume(positionWS + FrameBuffer::CameraPosAdjust[eyeIndex].xyz).a;
	if (SharedData::InInterior || SharedData::HideSky || SharedData::InMapMenu)
		return 1.0f;
	if (!VolumetricFogHasDirectionalShadowMap)
		return 1.0f;

	DirectionalShadowLightData directionalShadowLightData = DirectionalShadowLights[0];
	float shadowMapDepth = SharedData::GetScreenDepth(FrameBuffer::GetShadowDepth(positionWS, eyeIndex));
	if (shadowMapDepth >= directionalShadowLightData.EndSplitDistances.y)
		return 1.0f;

	float splitDenom = max(directionalShadowLightData.EndSplitDistances.x - directionalShadowLightData.StartSplitDistances.y, 1e-4f);
	float cascadeSelect = smoothstep(0.0f, 1.0f, saturate((shadowMapDepth - directionalShadowLightData.StartSplitDistances.y) / splitDenom));
	uint primaryCascade = (uint)cascadeSelect;

	float3 absolutePositionWS = positionWS + FrameBuffer::CameraPosAdjust[eyeIndex].xyz;
	float3 positionLS = mul(directionalShadowLightData.ShadowProj[primaryCascade], float4(absolutePositionWS, 1.0f)).xyz;
	if (any(positionLS.xy < 0.0f) || any(positionLS.xy > 1.0f))
		return 1.0f;

	float shadow = SampleDirectionalShadowPCF(positionLS, primaryCascade);

	[branch] if (cascadeSelect > 0.0f && cascadeSelect < 1.0f)
	{
		uint secondaryCascade = 1u - primaryCascade;
		float3 secondaryLS = mul(directionalShadowLightData.ShadowProj[secondaryCascade], float4(absolutePositionWS, 1.0f)).xyz;
		if (!any(secondaryLS.xy < 0.0f) && !any(secondaryLS.xy > 1.0f)) {
			float secondaryShadow = SampleDirectionalShadowPCF(secondaryLS, secondaryCascade);
			shadow = lerp(shadow, secondaryShadow, cascadeSelect);
		}
	}

	float fade = saturate(shadowMapDepth / max(directionalShadowLightData.EndSplitDistances.y, 1.0f));
	float fadeFactor = 1.0f - pow(fade * fade, 8.0f);
	return lerp(1.0f, shadow, fadeFactor);
}

float SampleDirectionalWorldShadow(float3 positionWS, uint eyeIndex)
{
	float worldShadow = ShadowSampling::GetWorldShadow(positionWS, FrameBuffer::CameraPosAdjust[eyeIndex].xyz, eyeIndex);
#	if defined(PHYSICAL_SKY)
	if (SharedData::physSkyData.enabled && !SharedData::InInterior && !SharedData::HideSky && !SharedData::InMapMenu)
		worldShadow *= dot(PhysSky::GetDirlightTransmittance(positionWS + FrameBuffer::CameraPosAdjust[eyeIndex].xyz, LinearSampler, true), 1.0f.xxx / 3.0f);
#	endif
	return worldShadow;
}
#endif

float3 ComputeSkyLightScattering(float3 positionWS, float3 viewDirection, uint eyeIndex, out float3 unoccludedLighting)
{
	float phaseG = SharedData::exponentialHeightFogSettings.volumetricFogScatteringDistribution;
	float skyVisibility = 1.0f;
	if (VolumetricFogHasSkylighting && !SharedData::InInterior) {
#if defined(VR)
		float3 skylightingPosition = positionWS + FrameBuffer::CameraPosAdjust[eyeIndex].xyz - FrameBuffer::CameraPosAdjust[0].xyz;
#else
		float3 skylightingPosition = positionWS;
#endif
		// Visibility SH uses directions toward the source, unlike the IBL cubemap projection.
		const sh2 phase = SphericalHarmonics::EvaluatePhaseHG(viewDirection, phaseG);
		const sh2 skylightingSH = Skylighting::SampleNoBias(skylightingPosition);
		const float visibility = SphericalHarmonics::FuncProductIntegral(skylightingSH, phase);
		skyVisibility = Skylighting::MixDiffuse(lerp(1.0f, saturate(visibility), Skylighting::GetFadeOutFactor(skylightingPosition)));
	}

	bool weatherLighting = SharedData::exponentialHeightFogSettings.useVanillaFogSettings != 0;
	float3 ambient = weatherLighting ? ExponentialHeightFog::GetFogAmbientColor(length(positionWS)) :
	                                   Color::GamutTransform(SharedData::exponentialHeightFogSettings.fogInscatteringColor.rgb) *
	                                       SharedData::exponentialHeightFogSettings.fogInscatteringColor.a;
	float3 skyLighting = ambient * skyVisibility;
	unoccludedLighting = ambient;
	[branch] if (VolumetricFogHasIBL)
	{
		skyLighting = ImageBasedLighting::GetPhaseIBLColorOccluded(viewDirection, phaseG, skyVisibility, positionWS);
		unoccludedLighting = ImageBasedLighting::GetPhaseIBLColorOccluded(viewDirection, phaseG, 1.0f, positionWS);
	}
	unoccludedLighting *= SharedData::exponentialHeightFogSettings.volumetricSkyLightingIntensity;
	return skyLighting * SharedData::exponentialHeightFogSettings.volumetricSkyLightingIntensity;
}

float3 GetFogLightDirection()
{
#if defined(PHYSICAL_SKY)
	if (SharedData::physSkyData.enabled && !SharedData::InInterior && !SharedData::HideSky)
		return PhysSky::GetCloudShadowLightDirection();
#endif
	return normalize(SharedData::DirLightDirection.xyz);
}

float3 ComputeDirectionalLightColor(float3 positionWS, uint eyeIndex)
{
	const float3 lightDirection = GetFogLightDirection();
	float3 dirLightColor = Color::DirectionalIrradiance();
#if defined(PHYSICAL_SKY)
	if (SharedData::physSkyData.enabled) {
		if (SharedData::physSkyData.volCloudUseSun != 0u && !SharedData::InInterior && !SharedData::HideSky)
			dirLightColor = SharedData::physSkyData.sunlightColor * SharedData::csUtilitySettings.directionalLightMult;
		// Only light Physical Sky owns crosses the atmosphere; surfaces receive a retained interior light unattenuated
		if (SharedData::physSkyData.directionalLightEnabled) {
			const float3 planetPosition = PhysSky::GetMediumPlanetPosition(positionWS);
			float3 physSkyTransmittance = lerp(1.0f, PhysSky::SampleAtmosphereLightTr(PhysSky::TexTrLut, LinearSampler, planetPosition, lightDirection), SharedData::physSkyData.trMix);
			dirLightColor *= saturate(physSkyTransmittance);
		}
	}
#endif
	return dirLightColor * ExponentialHeightFog::EvaluateHeightFogLightTransmittance(positionWS, FrameBuffer::CameraPosAdjust[eyeIndex].xyz, lightDirection);
}

#if defined(LIGHT_LIMIT_FIX)
#	if !defined(NATIVE_LLF)
float SampleLocalLightShadow(LightLimitFix::Light light, float3 positionWS, uint eyeIndex)
{
	float shadow = 1.0f;
	[branch] if (VolumetricFogHasLocalShadows && (light.lightFlags & LightLimitFix::LightFlags::Shadow) && light.shadowMapIndex < SharedData::lightLimitFixSettings.ShadowMapSlots)
	{
		bool shadowCoverage;
		float3 worldPositionWS = positionWS + FrameBuffer::CameraPosAdjust[eyeIndex].xyz;
		// One tap per cell: the fog volume's temporal history does the filtering the surface passes get from 8 taps.
		shadow = LightLimitFix::GetShadowLightShadow(light.shadowMapIndex, worldPositionWS, float2x2(1, 0, 0, 1), 1u, shadowCoverage);
	}
	return shadow;
}
#	endif

float ComputeLocalLightAttenuation(float distanceSqr, float3 toLight, float cellRadius, LightLimitFix::Light light)
{
	float distance = sqrt(max(distanceSqr, 1e-6f));

	// UE biases local light integration by froxel size to avoid singular bright voxels close to the light.
	if (light.lightFlags & LightLimitFix::LightFlags::InverseSquare) {
		distance = sqrt(max(distanceSqr, cellRadius * cellRadius));
	}

	return LightLimitFix::GetAttenuation(distance, light, toLight);
}

float3 AccumulateLocalLightScattering(
	uint3 coord,
	float3 cellOffset,
	float3 positionWS,
	float viewDepth,
	float3 viewDirection,
	uint eyeIndex)
{
	if (!VolumetricFogHasLocalLights)
		return 0.0f.xxx;

	float2 volumeUV = (float2(coord.xy) + cellOffset.xy) * VolumetricFogInvGridSize.xy;
	float2 screenUV = Stereo::ConvertFromStereoUV(volumeUV, eyeIndex);

	uint clusterIndex = 0;
	if (!LightLimitFix::GetClusterIndex(screenUV, viewDepth, positionWS, eyeIndex, clusterIndex))
		return 0.0f.xxx;

	LightLimitFix::LightGrid grid = LightLimitFix::GetLightGrid(clusterIndex);
	uint lightCount = min(grid.lightCount, (uint)MAX_CLUSTER_LIGHTS);

	uint cornerEyeIndex;
	float cornerViewDepth;
	// Advancing the cell coordinate at the stereo boundary would select the other eye's camera.
	float3 cellCornerWS = ExponentialHeightFog::ComputeCellWorldPosition(coord, cellOffset + 1.0f.xxx, cornerEyeIndex, cornerViewDepth);
	float cellRadius = max(length(cellCornerWS - positionWS), 1.0f);

	float phaseG = SharedData::exponentialHeightFogSettings.volumetricFogScatteringDistribution;
	float3 localScattering = 0.0f.xxx;
	[loop] for (uint lightIndex = 0; lightIndex < lightCount; lightIndex++)
	{
		uint clusteredLightIndex = LightLimitFix::GetLightIndex(grid.offset + lightIndex);
		LightLimitFix::Light light = LightLimitFix::LoadClusterLight(clusteredLightIndex, eyeIndex);
		if (LightLimitFix::IsLightIgnoredWithoutRoom(light))
			continue;

		// Lightning is integrated after the shared medium's history filter.
		if (light.lightFlags & (LightLimitFix::LightFlags::Disabled | LightLimitFix::LightFlags::Lightning))
			continue;

		float3 toLight = light.positionWS[eyeIndex].xyz - positionWS;
		float distanceSqr = dot(toLight, toLight);
		if (distanceSqr < 1e-6f)
			continue;

		float attenuation = ComputeLocalLightAttenuation(distanceSqr, toLight, cellRadius, light);
		if (attenuation < 1e-5f)
			continue;

#	if !defined(NATIVE_LLF)
		attenuation *= SampleLocalLightShadow(light, positionWS, eyeIndex);
		if (attenuation < 1e-5f)
			continue;
#	endif

		float3 L = toLight * rsqrt(distanceSqr);
		// Both L and viewDirection point toward a light ahead of the camera for forward scattering.
		float phase = PhaseFunctions::HenyeyGreenstein(dot(L, viewDirection), phaseG);

		const bool isPointLightLinear = light.lightFlags & LightLimitFix::LightFlags::Linear;
		float3 lightColor = Color::PointLight(light.color.xyz, isPointLightLinear, light.lightFlags) * attenuation * light.fade;
		localScattering += lightColor * phase;
	}

	return localScattering * DirectLighting::LampVisibility(positionWS + FrameBuffer::CameraPosAdjust[eyeIndex].xyz) *
	       SharedData::exponentialHeightFogSettings.volumetricLocalLightScatteringIntensity;
}
#else
float3 AccumulateLocalLightScattering(
	uint3 coord,
	float3 cellOffset,
	float3 positionWS,
	float viewDepth,
	float3 viewDirection,
	uint eyeIndex)
{
	return 0.0f.xxx;
}
#endif

float4 ComputeLightScattering(uint3 coord, float3 cellOffset
#ifdef VIEW_ATMOSPHERE_INJECTION
	,
	float sharedShadow, float3 materialPosition
#endif
)
{
	uint eyeIndex;
	float viewDepth;
	float3 positionWS = ExponentialHeightFog::ComputeCellWorldPosition(coord, cellOffset, eyeIndex, viewDepth);

#ifdef VIEW_ATMOSPHERE_INJECTION
	const ViewAtmosphere::Grid grid = ViewAtmosphere::Data[0].grids[MediumLevel];
	const float fogExtinction = ExponentialHeightFog::EvaluateFogExtinctionSegment(ViewAtmosphere::Distance(grid, coord.z), ViewAtmosphere::Distance(grid, coord.z + 1u), materialPosition, FrameBuffer::CameraPosAdjust[eyeIndex].xyz);
	const float3 fogAlbedo = saturate(SharedData::exponentialHeightFogSettings.volumetricFogAlbedo.rgb) * SharedData::exponentialHeightFogSettings.volumetricFogAlbedo.a;
	float4 materialScatteringAndExtinction = float4(fogExtinction * fogAlbedo, fogExtinction);
#else
	float4 materialScatteringAndExtinction = VBufferA[coord];
#endif
	float extinction = materialScatteringAndExtinction.w;
#ifdef VIEW_ATMOSPHERE_INJECTION
	if (extinction <= 0.0)
		return 0.0;
#endif

	float3 viewDirection = normalize(positionWS);
#if !defined(VOLUMETRIC_FOG_FAR_GRID)
	float3 localScattering = 0.0f.xxx;
#	ifdef VIEW_ATMOSPHERE_INJECTION
	if (MediumLevel == 0u)
#	endif
		localScattering = AccumulateLocalLightScattering(
			coord,
			cellOffset,
			positionWS,
			viewDepth,
			viewDirection,
			eyeIndex);
#else
	float3 localScattering = 0.0f.xxx;
#endif

	float phase = PhaseFunctions::HenyeyGreenstein(
		dot(GetFogLightDirection(), viewDirection),
		SharedData::exponentialHeightFogSettings.volumetricFogScatteringDistribution);

#ifdef VIEW_ATMOSPHERE_INJECTION
	float directionalShadow = sharedShadow;
#else
	float directionalShadow = SampleDirectionalShadow(positionWS, eyeIndex) *
	                          SampleDirectionalWorldShadow(positionWS, eyeIndex);
#endif
	float3 directionalLighting = ComputeDirectionalLightColor(positionWS, eyeIndex) *
	                             SharedData::exponentialHeightFogSettings.volumetricDirectionalScatteringIntensity;
	float3 directionalScattering =
		directionalLighting *
		directionalShadow *
		DirectLighting::SunTint(positionWS + FrameBuffer::CameraPosAdjust[eyeIndex].xyz) *
		phase;

	float3 unoccludedSky;
	float3 skyLighting = ComputeSkyLightScattering(positionWS, viewDirection, eyeIndex, unoccludedSky);

	float3 emissive = Color::GamutTransform(SharedData::exponentialHeightFogSettings.volumetricFogEmissive.rgb) *
	                  SharedData::exponentialHeightFogSettings.volumetricFogEmissive.a *
	                  extinction;

	float3 scattering;
	if (SharedData::exponentialHeightFogSettings.useVanillaFogSettings != 0) {
		float3 referenceLighting = unoccludedSky + directionalLighting / (4.0f * Math::PI);
		float3 actualLighting = skyLighting + directionalScattering;
		float3 modulation = referenceLighting > EPSILON_DIVISION ? clamp(actualLighting / max(referenceLighting, EPSILON_DIVISION.xxx), 0.0f, 2.0f) : 1.0f.xxx;
		float influence = saturate(SharedData::exponentialHeightFogSettings.fogLightingInfluence);
		scattering = ExponentialHeightFog::GetFogAmbientColor(length(positionWS)) * lerp(1.0f.xxx, modulation, influence) + localScattering * influence;
	} else {
		scattering = directionalScattering + skyLighting + localScattering;
	}
	scattering = Color::ApplyLinearSrgbTint(scattering, materialScatteringAndExtinction.rgb);
	return float4(max(scattering + emissive, 0.0f.xxx), extinction);
}

#endif
