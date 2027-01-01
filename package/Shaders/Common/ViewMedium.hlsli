#ifndef COMMON_VIEW_MEDIUM_HLSLI
#define COMMON_VIEW_MEDIUM_HLSLI

#include "Common/VR.hlsli"
#include "Common/VRStereoEffects.hlsli"
#include "Common/ViewAtmosphere.hlsli"

#ifdef PHYSICAL_SKY
#	include "PhysicalSky/Common.hlsli"
#endif

#ifdef MEDIUM_COMPOSITE
Texture2D<float4> TexMediumCloudDepth : register(t41);
#else
Texture2D<float4> TexMediumCloudDepth : register(t116);
#endif

namespace ViewMedium
{
#if defined(EXP_HEIGHT_FOG) && defined(PSHADER)
	float3 BlendVanillaFog(float3 color, float4 fog, float3 position, bool additive)
	{
		if (!ExponentialHeightFog::ShouldLayerVanillaFog())
			return color;
		float3 fogColor = Color::Fog(fog.rgb);
#	if defined(IBL)
		if (SharedData::iblSettings.EnableIBL)
			fogColor = ImageBasedLighting::GetFogIBLColor(fogColor, position);
#	endif
		return Color::BlendFog(color, additive ? 0.0.xxx : fogColor, fog.w);
	}
#endif

	// screenUV is the eye's own [0,1] UV; packed stereo UVs are derived here.
	ViewAtmosphere::Medium SampleHeightMedium(float3 position, float2 screenUV, uint eyeIndex, SamplerState samplerState)
	{
		ViewAtmosphere::Medium result = ViewAtmosphere::Identity();
		const bool viewAtmosphere = ViewAtmosphere::Enabled();
#ifdef EXP_HEIGHT_FOG
		// The haze and the height fog need the same color and never meet: FXC pastes it once.
		const bool heightFog = SharedData::exponentialHeightFogSettings.enabled &&
		                       (viewAtmosphere ? SharedData::exponentialHeightFogSettings.distanceHazeMaxOpacity > 0.0 : dot(position, position) > 1e-8 && ExponentialHeightFog::HasHeightFog());
		float3 fogColor = 0.0;
		[branch] if (heightFog)
			fogColor = ExponentialHeightFog::GetInscatteringColor(position, length(position), 0.0.xxx);
#endif
		if (viewAtmosphere) {
			const float4 clip = mul(FrameBuffer::CameraViewProjUnjittered[eyeIndex], float4(position, 1));
			const float2 volumeUv = clip.xy / max(clip.w, 1e-6) * float2(0.5, -0.5) + 0.5;
			result = ViewAtmosphere::Sample(volumeUv, length(position), samplerState, eyeIndex);
#ifdef EXP_HEIGHT_FOG
			if (heightFog) {
				const float opacity = ExponentialHeightFog::GetDistanceHazeOpacity(position);
				result.luminance += result.transmittance * opacity * ExponentialHeightFog::GetMediumFogFade() * ColorManagement::SceneToLinear(fogColor);
				result.transmittance *= 1.0 - opacity;
			}
#endif
		}
#ifdef EXP_HEIGHT_FOG
		else if (heightFog) {
			const float4 fog = ExponentialHeightFog::GetHeightFogOfColor(position, SharedData::GetWorldEyePosition(eyeIndex), fogColor, false, 0.0.xxxx, true);
			result.luminance = ColorManagement::SceneToLinear(fog.rgb) * (fog.a * ExponentialHeightFog::GetMediumFogFade());
			result.transmittance = 1.0 - fog.a;
		}
#endif
		return result;
	}

#ifdef MEDIUM_REMOVE_FRONT
	/** @brief What is left of a ray's medium behind its front part, for a color over which that front part is composited later. */
	ViewAtmosphere::Medium RemoveFront(ViewAtmosphere::Medium medium, ViewAtmosphere::Medium front)
	{
		// Where the front is opaque it hides the color anyway, so skip the division
		const float3 seen = step(1e-4, front.transmittance);
		const float3 frontT = max(front.transmittance, 1e-4);
		medium.transmittance = lerp(1.0, saturate(medium.transmittance / frontT), seen);
		medium.luminance = seen * max(medium.luminance - front.luminance, 0.0) / frontT;
		return medium;
	}
#endif

	/**
	 * @brief The view's fog and atmosphere in front of position, with the main view's clouds in front of it.
	 * @param fullCloudRay Take the clouds along the whole ray, as for a backdrop.
	 * @param fadeSource Fade the source behind the medium with the height fog's distance fade.
	 * @param cloudFadeShare 0 fades a cloud in over the 40 m past its depth. Above 0, over this share of the cloud's
	 * distance, centred on its depth: the cloud depth texture is low resolution, and a short fade traces its blocks
	 * across anything that rises into the cloud.
	 */
	ViewAtmosphere::Medium SampleViewMedium(float3 position, float2 screenUV, uint eyeIndex, SamplerState samplerState, bool fullCloudRay, bool fadeSource, float cloudFadeShare)
	{
		if (fullCloudRay && ViewAtmosphere::Enabled())
			position = normalize(position) * ViewAtmosphere::Data[0].grids[2].depth.y;
		ViewAtmosphere::Medium medium = SampleHeightMedium(position, screenUV, eyeIndex, samplerState);
#if defined(EXP_HEIGHT_FOG) && !defined(MULTBLEND) && !defined(MULTBLEND_DECAL)
		if (fadeSource && SharedData::exponentialHeightFogSettings.enabled)
			medium.transmittance *= ExponentialHeightFog::GetMediumFogFade();
#endif

#ifdef PHYSICAL_SKY
		if (!SharedData::physSkyData.enabled || !SharedData::physSkyData.enableVolumetricClouds)
			return medium;
#	ifdef MEDIUM_PREVIOUS_CLOUDS
		const float2 cloudScale = FrameBuffer::DynamicResolutionParams1.zw;
		float2 uv = FrameBuffer::GetPreviousDynamicResolutionAdjustedScreenPosition(Stereo::ConvertToStereoUV(screenUV, eyeIndex));
#	else
		const float2 cloudScale = FrameBuffer::DynamicResolutionParams1.xy;
		float2 uv = FrameBuffer::GetDynamicResolutionAdjustedScreenPosition(Stereo::ConvertToStereoUV(screenUV, eyeIndex));
#	endif
		uint2 dimensions;
		TexMediumCloudDepth.GetDimensions(dimensions.x, dimensions.y);
#	if defined(VR)
		uv = VRStereoEffects::ClampDynamicStereoUVToEyeTexel(uv, eyeIndex, dimensions, cloudScale);
#	endif
		const float2 maximum = max(floor(float2(dimensions) * cloudScale) - 0.5, 0.5);
		const float2 sampleUv = clamp(uv * float2(dimensions), 0.5, maximum) / float2(dimensions);
		const float4 metadata = TexMediumCloudDepth.SampleLevel(samplerState, sampleUv, 0);
		const float cloudDistance = metadata.x * 1000.0 / GAME_UNIT_TO_M;
		const float distance = length(position);
		float visibility = 1.0;
		if (!fullCloudRay)
			visibility = cloudFadeShare > 0.0 ? saturate(0.5 + (distance - cloudDistance) / max(cloudFadeShare * cloudDistance, 1e-3)) :
			                                    saturate((distance - cloudDistance) * GAME_UNIT_TO_M * 0.025);
		const float4 cloud = PhysSky::TexVolLum.SampleLevel(samplerState, sampleUv, 0);
		precise float cloudT = (1.0 - visibility) + visibility * PhysSky::TexVolTr.SampleLevel(samplerState, sampleUv, 0);
		if (cloudT >= 1.0)
			return medium;
		const float3 cloudL = cloud.rgb * visibility;
		const ViewAtmosphere::Medium front = SampleHeightMedium(position * (min(cloudDistance, distance) / max(distance, 1e-6)), screenUV, eyeIndex, samplerState);
		medium.luminance = lerp(front.luminance, medium.luminance, cloudT) + front.transmittance * cloudL;
		medium.transmittance *= cloudT;
#endif
		return medium;
	}

	ViewAtmosphere::Medium SampleViewMedium(float3 position, float2 screenUV, uint eyeIndex, SamplerState samplerState, bool fullCloudRay, bool fadeSource)
	{
		return SampleViewMedium(position, screenUV, eyeIndex, samplerState, fullCloudRay, fadeSource, 0.0);
	}

	ViewAtmosphere::Medium SampleViewMedium(float3 position, float2 screenUV, uint eyeIndex, SamplerState samplerState)
	{
		return SampleViewMedium(position, screenUV, eyeIndex, samplerState, false, true);
	}

	float3 CompositeViewMedium(float3 color, float3 position, float2 screenUV, uint eyeIndex, SamplerState samplerState, bool fullCloudRay, bool fadeSource)
	{
		const ViewAtmosphere::Medium medium = SampleViewMedium(position, screenUV, eyeIndex, samplerState, fullCloudRay, fadeSource);
		float3 luminance = medium.luminance;
#if defined(PHYSICAL_SKY) && defined(MEDIUM_COMPOSITE)
		if (SharedData::physSkyData.lightningColorIntensity.w > 0.0) {
			const float4 channel = PhysSky::TexLightningChannels.SampleLevel(samplerState, FrameBuffer::GetDynamicResolutionAdjustedScreenPosition(Stereo::ConvertToStereoUV(screenUV, eyeIndex)), 0);
			const float distance = channel.a * 1000.0 / GAME_UNIT_TO_M;
			if (distance > 0.0 && (fullCloudRay || distance < length(position)))
				luminance += channel.rgb * SampleHeightMedium(normalize(position) * distance, screenUV, eyeIndex, samplerState).transmittance;
		}
#endif
		return ColorManagement::SceneColor::ScaleAndAddLinear(color, medium.transmittance, luminance);
	}
}

#endif
