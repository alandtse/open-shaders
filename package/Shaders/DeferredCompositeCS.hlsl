
#include "Common/BRDF.hlsli"
#include "Common/Color.hlsli"
#include "Common/FrameBuffer.hlsli"
#include "Common/GBuffer.hlsli"
#include "Common/Math.hlsli"
#include "Common/MotionBlur.hlsli"
#include "Common/PreExposure.hlsli"
#include "Common/Shading.hlsli"
#include "Common/SharedData.hlsli"
#include "Common/Spherical Harmonics/SphericalHarmonics.hlsli"
#include "Common/VR.hlsli"
#include "Common/WindField.hlsli"

Texture2D<float3> SpecularTexture : register(t0);
Texture2D<unorm float3> AlbedoTexture : register(t1);
Texture2D<unorm float3> NormalRoughnessTexture : register(t2);
Texture2D<float3> MasksTexture : register(t3);
Texture2D<unorm float2> Masks2Texture : register(t9);
Texture2D<float4> GrassWindSpringDebug : register(t27);

RWTexture2D<float4> MainRW : register(u0);
RWTexture2D<float4> NormalTAAMaskSpecularMaskRW : register(u1);
RWTexture2D<float2> MotionVectorsRW : register(u2);

// 24/32-bit depth: TerrainBlending ON -> R32_FLOAT (no unorm),
// OFF -> R24_UNORM_X8_TYPELESS game depth (unorm).
#if defined(TERRAIN_BLENDING)
Texture2D<float> DepthTexture : register(t4);
#else
Texture2D<SCENE_DEPTH_FORMAT> DepthTexture : register(t4);
#endif

#if defined(DYNAMIC_CUBEMAPS) || defined(RAYTRACED_ILLUMINATION)
Texture2D<float3> ReflectanceTexture : register(t5);
#endif

#if defined(RAYTRACED_ILLUMINATION)
#	include "Common/IlluminationMaterialFlags.hlsli"
#	include "Common/ResolveIllumination.hlsli"
#endif

#if defined(DYNAMIC_CUBEMAPS)
TextureCube<float3> EnvTexture : register(t6);
TextureCube<float3> EnvReflectionsTexture : register(t7);

SamplerState LinearSampler : register(s0);
#endif

#if defined(SKYLIGHTING)
#	define SKYLIGHTING_PROBE_REGISTER t8
#	define SKYLIGHTING_COVERAGE_REGISTER t21
#	define SKYLIGHTING_ZENITH_REGISTER t22
#	include "Skylighting/Skylighting.hlsli"
#endif

#if defined(SSGI)
Texture2D<float4> SsgiAoTexture : register(t10);
#	if !defined(SSGI_AO_ONLY)
Texture2D<float4> SsgiYTexture : register(t11);
Texture2D<float4> SsgiCoCgTexture : register(t12);
Texture2D<float4> SsgiSpecularTexture : register(t13);

/** @brief Diffuse bounce luma (irradiance / PI) for a normal. */
float GetSSGIDiffuseY(float4 ilYSh, float3 normalWS)
{
	return max(0, SphericalHarmonics::FuncProductIntegral(ilYSh, SphericalHarmonics::EvaluateCosineLobe(normalWS)) / Math::PI);
}

/** @brief Bounce color from decoded luma; CoCg is stored at the scale of the diffuse luma. */
float3 GetSSGIColor(uint2 pixCoord, float4 ilYSh, float3 normalWS, float ilY)
{
	// Every hit decodes to at least its band 0 share, which bounds the ratio when the normal differs from the GI pass.
	const float minDiffuseY = max(GetSSGIDiffuseY(ilYSh, 0), EPSILON_DIVISION);
	const float2 coCg = SsgiCoCgTexture[pixCoord].xy * (ilY / max(GetSSGIDiffuseY(ilYSh, normalWS), minDiffuseY));
	return max(0, Color::YCoCgToRGB(float3(ilY, coCg)));
}
#	endif

void SampleSSGI(uint2 pixCoord, float3 normalWS, out float ao, out float3 il)
{
	ao = 1 - SsgiAoTexture[pixCoord].x;
#	if defined(SSGI_AO_ONLY)
	il = 0;
#	else
	float4 ssgiIlYSh = SsgiYTexture[pixCoord];
	// Linear decode: the GI pass cancels the cosine lobe per hit, which ZH3's nonlinear term would offset.
	il = GetSSGIColor(pixCoord, ssgiIlYSh, normalWS, GetSSGIDiffuseY(ssgiIlYSh, normalWS));
#	endif
}

void SampleSSGISpecular(uint2 pixCoord, sh2 lobe, inout float ao, out float3 il, in float3 normal, in float3 view, in float roughness)
{
	float NdotV = dot(normal, view);
	float alpha = roughness * roughness;
	ao = SpecularOcclusion(saturate(NdotV), alpha, ao);

#	if defined(SSGI_AO_ONLY)
	il = 0;
#	elif defined(SSGI_SPECULAR)
	float4 hq_spec = SsgiSpecularTexture[pixCoord];
	ao *= 1 - hq_spec.a;
	il = hq_spec.rgb;
#	else
	float4 ssgiIlYSh = SsgiYTexture[pixCoord];
	float ssgiIlY = SphericalHarmonics::FuncProductIntegral(ssgiIlYSh, lobe);
	il = GetSSGIColor(pixCoord, ssgiIlYSh, normal, ssgiIlY);
#	endif
}
#endif

#if defined(IBL)
#	if !defined(DYNAMIC_CUBEMAPS)
#		undef IBL
#	else
#		define IBL_DEFERRED
#		include "IBL/IBL.hlsli"
#	endif
#endif

#if defined(PHYSICAL_SKY)
#	define PS_DEFERRED_RSRCS
#	define PS_DEFERRED_SAMPLERS
// t16 TexApLut, t17 TexApShadow, t18 TexVolTr, t19 TexVolLum, t20 TexShadowVolume, s1 SampSv
#	include "PhysicalSky/Common.hlsli"
#endif

[numthreads(8, 8, 1)] void main(uint3 dispatchID : SV_DispatchThreadID) {
	// Early exit if dispatch thread is outside screen bounds
	if (any(dispatchID.xy >= uint2(SharedData::BufferDim.xy)))
		return;

	float2 uv = float2(dispatchID.xy + 0.5) * SharedData::BufferDim.zw;
	uv *= FrameBuffer::DynamicResolutionParams2.xy;  // adjust for dynamic res

	uint eyeIndex = Stereo::GetEyeIndexFromTexCoord(uv);

	uv = Stereo::ConvertFromStereoUV(uv, eyeIndex);

	float3 normalGlossiness = NormalRoughnessTexture[dispatchID.xy];
	float3 normalVS = GBuffer::DecodeNormal(normalGlossiness.xy);

	float3 diffuseColor = PreExposure::Decode(MainRW[dispatchID.xy].xyz);
	if (ENABLE_LL)
		diffuseColor = Color::SceneGammaToLinear(diffuseColor);
	float3 specularColor = PreExposure::Decode(SpecularTexture[dispatchID.xy]);
	float3 albedo = AlbedoTexture[dispatchID.xy];
#if defined(SSGI) || defined(RAYTRACED_ILLUMINATION) || defined(DEBUG)
	const float3 rasterMasks = MasksTexture[dispatchID.xy];
	const bool subsurfaceSkin = rasterMasks.x > 0.0;
	const float masks2AO = 1.0 - Masks2Texture[dispatchID.xy].x;
	if (subsurfaceSkin)
		albedo *= masks2AO;
#endif

	float4 positionWS;
	float depth = FrameBuffer::FarPlaneDepth();
#if defined(RAYTRACED_ILLUMINATION)
	const float3 eye = mul(FrameBuffer::CameraViewInverse[eyeIndex], float4(0, 0, 0, 1)).xyz;
	const uint4 receiverControls = RaytracedIllumination::Controls[uint2(0, 0)];
	const uint primaryBits = RaytracedIllumination::PrimaryDepth.Load(int3(dispatchID.xy, 0));
	const float receiverDepth = RaytracedIllumination::PrimaryDistance(primaryBits);
	const bool hasMaterial = IlluminationDirectOwned(rasterMasks.y) || any(normalGlossiness != 0) || any(albedo != 0);
	const bool actorMismatch = IlluminationActorMismatch(rasterMasks.y);
	const bool primaryHit = receiverDepth > 0 && hasMaterial;
	uint2 primarySize;
	RaytracedIllumination::PrimaryDepth.GetDimensions(primarySize.x, primarySize.y);
	const float2 primaryExtent = max(float2(primarySize), 1.0f);
	[branch] if (primaryHit) {
		// Native distances are radial. Use the same pixel centers as the primary ray generator.
		const float2 clip = (dispatchID.xy + 0.5f) / primaryExtent * float2(2, -2) + float2(-1, 1);
		const float4 mid = mul(FrameBuffer::CameraViewProjInverse[eyeIndex], float4(clip, 0.5f, 1));
		positionWS = float4(eye + normalize(mid.xyz / mid.w - eye) * receiverDepth, 1);
	} else
#else
	const bool primaryHit = false;
#endif
	{
		// Sky motion and surfaces outside native coverage still need their own position.
		depth = DepthTexture[dispatchID.xy];
		positionWS = float4(2 * float2(uv.x, -uv.y + 1) - 1, depth, 1);
		positionWS = mul(FrameBuffer::CameraViewProjInverse[eyeIndex], positionWS);
		positionWS.xyz /= positionWS.w;
		if (depth == FrameBuffer::FarPlaneDepth())
			MotionVectorsRW[dispatchID.xy] = MotionBlur::GetSSMotionVector(positionWS, positionWS, eyeIndex);
	}

	float glossiness = normalGlossiness.z;

	float3 linDiffuseColor = Color::IrradianceToLinear(diffuseColor);
	float3 normalWS = normalize(mul(FrameBuffer::CameraViewInverse[eyeIndex], float4(normalVS, 0)).xyz);

#if defined(SKYLIGHTING)
#	if defined(VR)
	float3 positionMS = positionWS.xyz + FrameBuffer::CameraPosAdjust[eyeIndex].xyz - FrameBuffer::CameraPosAdjust[0].xyz;
#	else
	float3 positionMS = positionWS.xyz;
#	endif
	// Normal-biased, like forward Lighting.hlsl: a reflection-vector bias slides along grazing surfaces and shows the probe grid.
	sh2 skylightingSH = Skylighting::Sample(positionMS, normalWS);
#endif

#if defined(SSGI)

	float ssgiAo;
	float3 ssgiIl;
	SampleSSGI(dispatchID.xy, normalWS, ssgiAo, ssgiIl);

	// Masks2 is cleared to 0 for pixels with no vertex AO contribution, so vertexAO defaults to 1.
	float vertexAO = subsurfaceSkin ? 1.0 : masks2AO;
	ssgiAo = saturate(ssgiAo / max(vertexAO, EPSILON_DIVISION));

	float3 linAlbedo = Color::IrradianceToLinear(albedo / Color::PBRLightingScale);
	float3 multiBounceSSGIAo = MultiBounceAO(linAlbedo, ssgiAo);

	float3 vanillaDALC = Color::Ambient(max(0, SharedData::GetAmbient(normalWS)));
	float3 directionalAmbientColor = vanillaDALC;

#	if defined(IBL)
	[branch] if (SharedData::iblSettings.EnableIBL)
	{
#		if defined(SKYLIGHTING)
		float skylightingDiffuse = Skylighting::EvaluateDiffuse(skylightingSH, normalWS, Skylighting::GetFadeOutFactor(positionMS));
		directionalAmbientColor = ImageBasedLighting::GetDiffuseIBLOccluded(vanillaDALC, -normalWS, skylightingDiffuse, positionWS.xyz);
#		else
		directionalAmbientColor = ImageBasedLighting::GetDiffuseIBL(vanillaDALC, -normalWS, positionWS.xyz);
#		endif
	}
#	endif

	float3 ambientYCoCg = Color::RGBToYCoCg(directionalAmbientColor * albedo);
	ambientYCoCg.x = MasksTexture[dispatchID.xy].z;
	directionalAmbientColor = max(0, Color::YCoCgToRGB(ambientYCoCg));

	{
		float maxScale = 1.0;
		if (directionalAmbientColor.x > 0.0)
			maxScale = min(maxScale, diffuseColor.x / directionalAmbientColor.x);
		if (directionalAmbientColor.y > 0.0)
			maxScale = min(maxScale, diffuseColor.y / directionalAmbientColor.y);
		if (directionalAmbientColor.z > 0.0)
			maxScale = min(maxScale, diffuseColor.z / directionalAmbientColor.z);
		directionalAmbientColor *= maxScale;

		diffuseColor = max(0.0, diffuseColor - directionalAmbientColor);
		linDiffuseColor = Color::IrradianceToLinear(diffuseColor);
		linDiffuseColor *= sqrt(multiBounceSSGIAo);
		diffuseColor = Color::IrradianceToGamma(linDiffuseColor);
		diffuseColor += Color::IrradianceToGamma(Color::IrradianceToLinear(directionalAmbientColor) * multiBounceSSGIAo);
		linDiffuseColor = Color::IrradianceToLinear(diffuseColor);
	}

	linDiffuseColor += ssgiIl * linAlbedo;
#endif

	float3 color = linDiffuseColor + specularColor;

#if defined(RAYTRACED_ILLUMINATION)
	float rayGloss = 0, reflectionWeight = 0;
	float3 rayReflectance = 0;
	float3 nativeDiffuse = 0;
	bool nativeResponse = false;
	bool physicalLighting = false;
	bool ambientOnly = !primaryHit || actorMismatch;
	bool validReceiver = false;
	float3 physicalAmbient = 0;
	float4 materialPreview = 0;
	[branch] if (primaryHit && !actorMismatch && (receiverControls.x & (kHitSignals | kMaterialControl))) {
		const float4 surface = RaytracedIllumination::Receivers.Load(int4(dispatchID.xy, RaytracedIllumination::kSurface, 0));
		const float4 water = RaytracedIllumination::Receivers.Load(int4(dispatchID.xy, RaytracedIllumination::kWater, 0));
		validReceiver = any(surface.xyz != 0) && surface.w != RaytracedIllumination::kMissingSurface;
		ambientOnly = water.w == 0 && !validReceiver;
		if (water.w == 0 && validReceiver) {
			nativeResponse = RaytracedIllumination::HasOpaqueResponse(water);
			float4 response = 0;
			[branch] if (nativeResponse) {
				response = RaytracedIllumination::Receivers.Load(int4(dispatchID.xy, RaytracedIllumination::kWaterMotionDepth, 0));
				nativeDiffuse = response.rgb;
			}
			if ((receiverControls.x & kHitReflection) && surface.w >= 0 && water.x > 0) {
				rayGloss = surface.w;
				reflectionWeight = water.x;
				[branch] if (nativeResponse) {
					rayReflectance = float3(RaytracedIllumination::Receivers.Load(int4(dispatchID.xy, RaytracedIllumination::kMotion, 0)).w,
						RaytracedIllumination::Receivers.Load(int4(dispatchID.xy, RaytracedIllumination::kSpecularDepthDelta, 0)).z, response.w);
				} else {
					rayReflectance = ReflectanceTexture[dispatchID.xy] * reflectionWeight;
				}
			}
		}
		[branch] if ((receiverControls.x & kMaterialControl) && (nativeResponse || water.w != 0)) {
			uint width, height, layers;
			RaytracedIllumination::Receivers.GetDimensions(width, height, layers);
			[branch] if (layers >= kIlluminationMaterialLayers) {
				const float4 resolved = RaytracedIllumination::Receivers.Load(int4(dispatchID.xy, RaytracedIllumination::kMaterialLighting, 0));
				physicalLighting = resolved.w == RaytracedIllumination::kPhysicalLighting;
				if (physicalLighting) {
					color = RaytracedIllumination::Receivers.Load(int4(dispatchID.xy, RaytracedIllumination::kRadiance, 0)).rgb;
					physicalAmbient = resolved.rgb;
					normalWS = surface.xyz;
				}
				if (resolved.w == RaytracedIllumination::kAddDirect)
					color += resolved.rgb;
				if (resolved.w == RaytracedIllumination::kMaterialPreview)
					materialPreview = resolved;
			}
		}
	}
	[branch] if (ambientOnly && hasMaterial && (receiverControls.x & kHitReflection)) {
		// If there is no native receiver, retain the material's environment response.
		const uint controls = SharedData::lightLimitFixSettings.ReflectionControls;
		const float3 lobe = ReflectanceTexture[dispatchID.xy];
		rayGloss = RaytracedIllumination::ReflectionGloss(glossiness, controls);
		if (all(isfinite(lobe)) && 1 - rayGloss <= asfloat(receiverControls.y)) {
			reflectionWeight = RaytracedIllumination::OpaqueReflectionWeight(lobe, rayGloss, controls);
			rayReflectance = lobe * reflectionWeight;
		}
	}
	if (physicalLighting || any(albedo > 0) || any(rayReflectance > 0)) {
		RaytracedIllumination::Lighting light = (RaytracedIllumination::Lighting)0;
		const uint signals = (receiverControls.x & (kHitGI | kHitAO)) | (reflectionWeight > 0 ? kHitReflection : 0u);
		[branch] if (validReceiver && signals)
			light = RaytracedIllumination::Resolve(dispatchID.xy, normalWS, rayGloss, receiverDepth, signals, receiverControls.w);
		[branch] if ((receiverControls.z & kHitScreenAO) && primaryHit && !actorMismatch) {
			const float radius = max(1u, (receiverControls.z >> kHitAORadiusShift) & kHitAOQuantization);
			const float strength = float(receiverControls.z >> kHitAOStrengthShift) / kHitAOQuantization;
			light.occlusion = strength * RaytracedIllumination::ScreenOcclusion(int2(dispatchID.xy), positionWS.xyz, normalWS, radius, eye, primaryExtent);
		}
		float3 receiver = nativeDiffuse;
		[branch] if (!nativeResponse)
			receiver = Color::IrradianceToLinear(albedo);
		if (light.occlusion > 0) {
			float3 ambientContribution = physicalAmbient;
			[branch] if (!physicalLighting) {
				// Masks.z carries raster ambient luminance. Never occlude the direct or specular terms.
				const float3 ambient = Color::Ambient(max(0, SharedData::GetAmbient(normalWS))) * albedo;
				const float luminance = Color::RGBToYCoCg(ambient).x;
				const float3 contribution = min(max(0, diffuseColor), ambient * saturate(rasterMasks.z / max(luminance, EPSILON_DIVISION)));
				ambientContribution = Color::IrradianceToLinear(contribution);
			}
			const float vertexAO = subsurfaceSkin ? 1 : masks2AO;
			const float visibility = saturate((1 - light.occlusion) / max(vertexAO, EPSILON_DIVISION));
			color -= ambientContribution * (1 - MultiBounceAO(saturate(receiver), visibility));
		}
		color += light.diffuse * receiver;

		if (reflectionWeight > 0 && all(isfinite(positionWS.xyz))) {
			const float3 reflected = reflect(normalize(positionWS.xyz - eye), normalWS);
			const float3 fallback = Color::IrradianceToLinear(Color::Ambient(max(0, SharedData::GetAmbient(reflected))) * Color::ReflectionNormalisationScale);
			color += rayReflectance * (light.specular.rgb + fallback * (1.0f - saturate(light.specular.a)));
		}
	}
#endif

#if defined(DYNAMIC_CUBEMAPS)

	float3 reflectance = ReflectanceTexture[dispatchID.xy];

	if (any(reflectance > 0.0)) {
		float3 V = -normalize(positionWS.xyz);
		float3 R = reflect(-V, normalWS);

		float roughness = 1.0 - glossiness;
		float level = roughness * 8.0;

		sh2 specularLobe = SphericalHarmonics::FauxSpecularLobe(normalWS, V, roughness);

		float3 finalIrradiance = 0;

		float directionalAmbientColorSpecular = Color::RGBToLuminance(Color::Ambient(max(0, SharedData::GetAmbient(R)))) * Color::ReflectionNormalisationScale;
#	if defined(IBL) || defined(SKYLIGHTING)
		float skylightingSpecular = 1.0;
		float skylightingVisibility = 1.0;
#	endif

#	if defined(SKYLIGHTING)
		sh2 skylightingSpecularSH = Skylighting::SampleSpecular(skylightingSH, positionMS);
		float skylightingFadeOut = Skylighting::GetHorizontalFadeOutFactor(positionMS);
		skylightingSpecular = Skylighting::EvaluateSpecular(skylightingSpecularSH, specularLobe, skylightingFadeOut);
		skylightingVisibility = Skylighting::EvaluateVisibility(skylightingSpecularSH, skylightingFadeOut);
#	endif

#	if defined(IBL)
		[branch] if (SharedData::iblSettings.EnableIBL)
		{
			float3 envSpecular;
			float3 skySpecular;
			ImageBasedLighting::ComputeSpecularIBL(
				EnvTexture,
				EnvReflectionsTexture,
				LinearSampler,
				R,
				level,
				directionalAmbientColorSpecular,
				skylightingSpecular,
				skylightingVisibility,
				envSpecular,
				skySpecular);

			float3 reflectionsSpecular = Color::IrradianceToLinear(EnvReflectionsTexture.SampleLevel(LinearSampler, R, level)) * SharedData::iblSettings.SkyIBLScale;
#		if defined(SKYLIGHTING)
			reflectionsSpecular *= skylightingSpecular;
#		endif
			finalIrradiance = ImageBasedLighting::ApplyAmbientReflectionFallback(envSpecular, skySpecular, reflectionsSpecular, positionWS.xyz);
		}
		else
#	endif
		{
			// Fallback without IBL: normalize-by-luminance with DALC
#	if defined(INTERIOR)
			float3 specularIrradiance = EnvTexture.SampleLevel(LinearSampler, R, level);
			float specularIrradianceLuminance = Color::RGBToLuminance(EnvTexture.SampleLevel(LinearSampler, R, 15));
			specularIrradiance = (specularIrradiance / max(specularIrradianceLuminance, 0.001)) * directionalAmbientColorSpecular;
			finalIrradiance = Color::IrradianceToLinear(specularIrradiance);
#	elif defined(SKYLIGHTING)
			float3 specularIrradianceReflections = 0.0;
			if (skylightingSpecular > 0.0) {
				specularIrradianceReflections = EnvReflectionsTexture.SampleLevel(LinearSampler, R, level);
				float lum = Color::RGBToLuminance(EnvReflectionsTexture.SampleLevel(LinearSampler, R, 15));
				specularIrradianceReflections = (specularIrradianceReflections / max(lum, 0.001)) * directionalAmbientColorSpecular;
				specularIrradianceReflections = Color::IrradianceToLinear(specularIrradianceReflections);
			}
			float3 specularIrradiance = 0.0;
			if (skylightingSpecular < 1.0) {
				specularIrradiance = EnvTexture.SampleLevel(LinearSampler, R, level);
				float lum = Color::RGBToLuminance(EnvTexture.SampleLevel(LinearSampler, R, 15));
				float dalcScaled = Color::IrradianceToGamma(Color::IrradianceToLinear(directionalAmbientColorSpecular) * skylightingSpecular);
				specularIrradiance = (specularIrradiance / max(lum, 0.001)) * dalcScaled;
				specularIrradiance = Color::IrradianceToLinear(specularIrradiance);
			}
			finalIrradiance = lerp(specularIrradiance, specularIrradianceReflections, skylightingSpecular);
#	else
			float3 specularIrradiance = EnvReflectionsTexture.SampleLevel(LinearSampler, R, level);
			float specularIrradianceLuminance = Color::RGBToLuminance(EnvReflectionsTexture.SampleLevel(LinearSampler, R, 15));
			specularIrradiance = (specularIrradiance / max(specularIrradianceLuminance, 0.001)) * directionalAmbientColorSpecular;
			finalIrradiance = Color::IrradianceToLinear(specularIrradiance);
#	endif
		}

#	if defined(SSGI)
		float3 ssgiIlSpecular;
		SampleSSGISpecular(dispatchID.xy, specularLobe, ssgiAo, ssgiIlSpecular, normalWS, V, roughness);

		finalIrradiance = (finalIrradiance * ssgiAo);

		ssgiIlSpecular = Color::RGBToYCoCg(ssgiIlSpecular);
		if (ssgiIlSpecular.x > 0.0) {
			ssgiIlSpecular = max(0, Color::YCoCgToRGB(float3(ssgiIlSpecular.x, lerp(ssgiIlSpecular.yz, Color::RGBToYCoCg(finalIrradiance).yz, 0.5))));
		} else {
			ssgiIlSpecular = 0;
		}

		finalIrradiance += ssgiIlSpecular;
#	endif

		color += reflectance * finalIrradiance;
	}

#endif

#if defined(PHYSICAL_SKY)
	if (SharedData::physSkyData.enabled && (primaryHit || FrameBuffer::ToStandardDepth(depth) < 1 - 1e-6)) {
		float3 workingColor = PhysSky::CompositeAerialPerspective(Color::IrradianceToGamma(color), normalize(positionWS.xyz), dispatchID.xy, length(positionWS.xyz), PhysSky::SampSv);
		color = Color::IrradianceToLinear(workingColor);
	}
#endif

	color = Color::SceneLinearToGamma(color);

#if defined(DEBUG)

#	if defined(VR)
	uv.x += (eyeIndex ? 0.1 : -0.1);
#	endif  // VR

	if (uv.x < 0.5 && uv.y < 0.5) {
		color = color;
	} else if (uv.x < 0.5) {
		color = albedo;
	} else if (uv.y < 0.5) {
		color = normalVS;
	} else {
		color = glossiness;
	}

#endif

	[branch] if (SharedData::windSettings.windFieldDebugEnabled != 0u && (primaryHit || depth < 1.0f))
	{
		float3 worldPosition = positionWS.xyz + FrameBuffer::CameraPosAdjust[eyeIndex].xyz;
		uint debugView = SharedData::windSettings.windFieldDebugView;
		if (debugView == 5u) {
			color = 0.0f;
			if (SharedData::WindFieldSpringDebug.z > 0.0f) {
				float2 springUV = (worldPosition.xy - SharedData::WindFieldSpringDebug.xy) /
				                  SharedData::WindFieldSpringDebug.z;
				if (all(springUV >= 0.0f) && all(springUV <= 1.0f)) {
					uint springWidth, springHeight;
					GrassWindSpringDebug.GetDimensions(springWidth, springHeight);
					uint2 springCell = min(uint2(springUV * float2(springWidth, springHeight)),
						uint2(springWidth - 1u, springHeight - 1u));
					float3 springResponse = GrassWindSpringDebug.Load(int3(springCell, 0)).xyz;
					float springMagnitude = saturate(length(springResponse.xy) /
													 max(SharedData::WindFieldSpringDebug.w, EPSILON_WIND_GEOMETRY));
					color = lerp(Color::TurboColormap(springMagnitude), float3(1.0f, 1.0f, 1.0f), springResponse.z * 0.25f);
				}
			}
		} else if (debugView == 6u) {
			WindField::TransientImpulseSample impulseSample = WindField::SampleCurrentTransientImpulses(worldPosition);
			float intensity = saturate(impulseSample.intensity);
			color = Color::TurboColormap(intensity) * intensity;
		} else {
			WindField::WindSample currentSample = WindField::SampleField(
				worldPosition, SharedData::WindFieldCurrent, SharedData::WindFieldTuning);
			WindField::WindSample previousSample = currentSample;
			if (debugView >= 2u && SharedData::WindFieldTransitionData.x < 1.0f)
				previousSample = WindField::SampleField(
					worldPosition, SharedData::WindFieldTransition, SharedData::WindFieldTuning);
			WindField::WindSample displayedSample = WindField::SampleCurrent(worldPosition, 1.0f, 1.0f);
			if (debugView == 1u)
				displayedSample = currentSample;
			else if (debugView == 2u)
				displayedSample = previousSample;
			else if (debugView == 3u) {
				if (((dispatchID.x / 16u + dispatchID.y / 16u) & 1u) != 0u)
					displayedSample = previousSample;
			} else if (debugView == 4u) {
				if (dispatchID.x * 2u < uint(SharedData::BufferDim.x))
					displayedSample = previousSample;
			}
			float ambientPressure = saturate((displayedSample.ambientGust - 0.5f) * 2.0f);
			color = Color::TurboColormap(max(ambientPressure, saturate(displayedSample.transientImpulse)));
		}
	}

#if defined(RAYTRACED_ILLUMINATION)
	const uint materialView = receiverControls.x >> kMaterialViewShift;
	const bool coverage = (receiverControls.x & kCoverageControl) != 0;
	[branch] if (coverage || materialView == kViewPrimaryMatch) {
		// Only the developer views compare raster and DXR depth. Neither feeds back into lighting.
		const float z = DepthTexture[dispatchID.xy];
		const float2 clip = 2 * float2(uv.x, 1 - uv.y) - 1;
		const float4 projected = mul(FrameBuffer::CameraViewProjInverse[eyeIndex], float4(clip, z, 1));
		const float rasterDistance = z != FrameBuffer::FarPlaneDepth() && abs(projected.w) > EPSILON_DIVISION_FINE ?
			length(projected.xyz / projected.w - eye) : 0;
		const bool agrees = IlluminationReceiver::Matches(rasterDistance, receiverDepth);
		if (coverage) {
			if (!receiverDepth)
				color = rasterDistance ? float3(1, 0, 1) : 0;
			else if (agrees)
				color = float3(0, 0.7f, 0.2f);
			else
				color = rasterDistance && receiverDepth > rasterDistance ? float3(1, 0.15f, 0) : float3(0, 0.5f, 1);
		} else if (receiverDepth || rasterDistance) {
			const bool moving = asfloat(primaryBits) < 0;
			if (any(dispatchID.xy >= primarySize))
				color = float3(1, 0, 1);
			else if (agrees)
				color = moving ? float3(0, 1, 0) : float3(0.1f, 0.15f, 0.25f);
			else
				color = moving ? float3(1, 0, 0) : float3(1, 0.5f, 0);
		}
	} else if (materialView && hasMaterial)
		color = materialPreview.w > 0 ? materialPreview.rgb : float3(1, 0, 1);
#endif
	MainRW[dispatchID.xy] = float4(PreExposure::Encode(color), 1.0);
	NormalTAAMaskSpecularMaskRW[dispatchID.xy] = float4(GBuffer::EncodeNormalVanilla(normalVS), 0.0, 0.0);
}
