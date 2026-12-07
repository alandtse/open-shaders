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
		const float3 planetPosition = PhysSky::GetMediumPlanetPosition(positionWS);
		float3 physSkyTransmittance = lerp(1.0f, PhysSky::SampleAtmosphereLightTr(PhysSky::TexTrLut, LinearSampler, planetPosition, lightDirection), SharedData::physSkyData.trMix);
		dirLightColor *= saturate(physSkyTransmittance);
	}
#endif
	return dirLightColor * ExponentialHeightFog::EvaluateHeightFogLightTransmittance(positionWS, FrameBuffer::CameraPosAdjust[eyeIndex].xyz, lightDirection);
}

#if defined(LIGHT_LIMIT_FIX)
#	if defined(NATIVE_LLF)
#		include "Common/NativeFogPublication.hlsli"
Texture2DArray<uint> NativeFogVisibility : register(t38);

uint NativeFogWord(uint word)
{
	return NativeFogVisibility.Load(int4(LightLimitFix::NativeFroxelTexel(word), 0));
}

float4 NativeFogVector(uint word)
{
	return asfloat(uint4(NativeFogWord(word), NativeFogWord(word + 1u),
		NativeFogWord(word + 2u), NativeFogWord(word + 3u)));
}

// Project the actual world receiver into the completed producer's lattice.
// Never index historical visibility by today's camera-space coordinates.
uint2 NativeFogReceiver(float3 worldPosition)
{
	const uint2 invalid = uint2(0xffffffffu, 0u);
	if (NativeFogWord(0u) != kFogPublicationMagic)
		return invalid;
	const uint3 size = uint3(NativeFogWord(1u), NativeFogWord(2u), NativeFogWord(3u));
	const uint count = NativeFogWord(4u);
	const uint words = NativeFogWord(5u);
	if (any(size == 0u) || count == 0u || count > kFogEmitterCapacity || words != (count + 31u) / 32u)
		return invalid;
	const float4 eye = NativeFogVector(8u);
	const float4 slices = NativeFogVector(12u);
	const float4x4 viewProjection = float4x4(NativeFogVector(16u), NativeFogVector(20u), NativeFogVector(24u), NativeFogVector(28u));
	const float4x4 view = float4x4(NativeFogVector(32u), NativeFogVector(36u), NativeFogVector(40u), NativeFogVector(44u));
	const float3 relative = worldPosition - eye.xyz;
	const float4 clip = mul(viewProjection, float4(relative, 1.0f));
	if (!all(isfinite(clip)) || clip.w <= 0.0f)
		return invalid;
	const float2 uv = clip.xy / clip.w * float2(0.5f, -0.5f) + 0.5f;
	if (any(uv < 0.0f) || any(uv >= 1.0f))
		return invalid;
	float slice;
	if (NativeFogWord(6u) != 0u) {
		const float distance = length(relative);
		if (distance < slices.x || distance >= slices.y || slices.z <= 0.0f || slices.w <= 0.0f)
			return invalid;
		slice = size.z * log2(1.0f + (distance - slices.x) / slices.z) / slices.w;
	} else {
		const float depth = abs(mul(view, float4(relative, 1.0f)).z);
		const float argument = depth * slices.x + slices.y;
		if (argument <= 0.0f || slices.z <= 0.0f)
			return invalid;
		slice = log2(argument) * slices.z;
	}
	if (!isfinite(slice) || slice < 0.0f || slice >= size.z)
		return invalid;
	const uint3 coord = uint3(uv * float2(size.xy), slice);
	return uint2(kFogMetadataWords + words * (coord.x + size.x * (coord.y + size.y * coord.z)), count);
}
#	endif

float SampleLocalLightShadow(LightLimitFix::Light light, float3 positionWS, uint eyeIndex, uint2 fogReceiver, uint sourceIndex)
{
#	if defined(NATIVE_LLF)
	// The producer's bit index is valid only for the same ray geometry.
	// Changed, inserted or reordered emitters remain unshadowed until a
	// matching generation arrives; never read another emitter's bit.
	if (fogReceiver.x == 0xffffffffu || sourceIndex >= fogReceiver.y)
		return 1.0f;
	const uint tokenWord = kFogHeaderWords + sourceIndex * 2u;
	const uint2 token = uint2(NativeFogWord(tokenWord), NativeFogWord(tokenWord + 1u));
	const uint2 currentToken = uint2(asuint(light.positionWS[0].w), asuint(light.positionWS[1].w));
	if (all(token == 0u) || any(token != currentToken))
		return 1.0f;
	const uint visibility = NativeFogWord(fogReceiver.x + (sourceIndex >> 5u));
	return (visibility & (1u << (sourceIndex & 31u))) == 0u ? 1.0f : 0.0f;
#	else
	float shadow = 1.0f;
	[branch] if (VolumetricFogHasLocalShadows && (light.lightFlags & LightLimitFix::LightFlags::Shadow) && light.shadowMapIndex < SharedData::lightLimitFixSettings.ShadowMapSlots)
	{
		bool shadowCoverage;
		float3 worldPositionWS = positionWS + FrameBuffer::CameraPosAdjust[eyeIndex].xyz;
		// One tap per cell: the fog volume's temporal history does the filtering the surface passes get from 8 taps.
		shadow = LightLimitFix::GetShadowLightShadow(light.shadowMapIndex, worldPositionWS, float2x2(1, 0, 0, 1), 1u, shadowCoverage);
	}
	return shadow;
#	endif
}

float ComputeLocalLightAttenuation(float distanceSqr, float cellRadius, LightLimitFix::Light light)
{
	float distance = sqrt(max(distanceSqr, 1e-6f));

	// UE biases local light integration by froxel size to avoid singular bright voxels close to the light.
	if (light.lightFlags & LightLimitFix::LightFlags::InverseSquare) {
		distance = sqrt(max(distanceSqr, cellRadius * cellRadius));
	}

	return LightLimitFix::GetAttenuation(distance, light);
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
#	ifdef NATIVE_LLF
	uint lightCount = grid.lightCount;
#	else
	uint lightCount = min(grid.lightCount, (uint)MAX_CLUSTER_LIGHTS);
#	endif

	uint cornerEyeIndex;
	float cornerViewDepth;
	// Advancing the cell coordinate at the stereo boundary would select the other eye's camera.
	float3 cellCornerWS = ExponentialHeightFog::ComputeCellWorldPosition(coord, cellOffset + 1.0f.xxx, cornerEyeIndex, cornerViewDepth);
	float cellRadius = max(length(cellCornerWS - positionWS), 1.0f);

	float phaseG = SharedData::exponentialHeightFogSettings.volumetricFogScatteringDistribution;
	float3 localScattering = 0.0f.xxx;
	uint2 fogReceiver = uint2(0xffffffffu, 0u);
#	if defined(NATIVE_LLF)
	fogReceiver = NativeFogReceiver(positionWS + FrameBuffer::CameraPosAdjust[eyeIndex].xyz);
#	endif
	[loop] for (uint lightIndex = 0; lightIndex < lightCount; lightIndex++)
	{
		uint clusteredLightIndex = LightLimitFix::GetLightIndex(grid.offset + lightIndex);
		LightLimitFix::Light light = LightLimitFix::LoadClusterLight(clusteredLightIndex, eyeIndex);

		// Lightning is integrated after the shared medium's history filter.
		if (light.lightFlags & (LightLimitFix::LightFlags::Disabled | LightLimitFix::LightFlags::Lightning))
			continue;

		float3 toLight = light.positionWS[eyeIndex].xyz - positionWS;
		float distanceSqr = dot(toLight, toLight);
		if (distanceSqr < 1e-6f)
			continue;

		float attenuation = ComputeLocalLightAttenuation(distanceSqr, cellRadius, light);
#	if defined(NATIVE_LLF)
		attenuation *= NativeConeFalloff(light.nativeSpot, toLight);
#	endif
		if (attenuation < 1e-5f)
			continue;

		attenuation *= SampleLocalLightShadow(light, positionWS, eyeIndex, fogReceiver, clusteredLightIndex);
		if (attenuation < 1e-5f)
			continue;

		float3 L = toLight * rsqrt(distanceSqr);
		// Both L and viewDirection point toward a light ahead of the camera for forward scattering.
		float phase = ExponentialHeightFog::HenyeyGreenstein(dot(L, viewDirection), phaseG);

		const bool isPointLightLinear = light.lightFlags & LightLimitFix::LightFlags::Linear;
		float3 lightColor = Color::PointLight(light.color.xyz, isPointLightLinear, light.lightFlags) * attenuation * light.fade;
		localScattering += lightColor * phase;
	}

	return localScattering *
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

	float phase = ExponentialHeightFog::HenyeyGreenstein(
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
