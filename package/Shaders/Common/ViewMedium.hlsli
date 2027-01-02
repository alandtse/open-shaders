#ifndef COMMON_VIEW_MEDIUM_HLSLI
#define COMMON_VIEW_MEDIUM_HLSLI

#include "Common/Math.hlsli"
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
	/** @brief Whether the view's haze stands in grids, which only Physical Sky fills. */
	bool HasGrids()
	{
#ifdef PHYSICAL_SKY
		return ViewAtmosphere::Enabled();
#else
		return false;
#endif
	}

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

	// screenUV is the eye's own [0,1] UV; packed stereo UVs are derived here. fogColor is the ray's GetInscatteringColor.
	ViewAtmosphere::Medium SampleHeightMediumOfColor(float3 position, float2 screenUV, uint eyeIndex, SamplerState samplerState, float3 fogColor)
	{
		ViewAtmosphere::Medium result = ViewAtmosphere::Identity();
		if (HasGrids()) {
			const float4 clip = mul(FrameBuffer::CameraViewProjUnjittered[eyeIndex], float4(position, 1));
			const float2 volumeUv = clip.xy / max(clip.w, 1e-6) * float2(0.5, -0.5) + 0.5;
			result = ViewAtmosphere::Sample(volumeUv, length(position), samplerState, eyeIndex);
#ifdef EXP_HEIGHT_FOG
			if (SharedData::exponentialHeightFogSettings.enabled && SharedData::exponentialHeightFogSettings.distanceHazeMaxOpacity > 0.0) {
				const float opacity = ExponentialHeightFog::GetDistanceHazeOpacity(position);
				result.luminance += result.transmittance * opacity * ExponentialHeightFog::GetMediumFogFade() * ColorManagement::SceneToLinear(fogColor);
				result.transmittance *= 1.0 - opacity;
			}
#endif
		}
#ifdef EXP_HEIGHT_FOG
		else if (SharedData::exponentialHeightFogSettings.enabled && dot(position, position) > 1e-8 && ExponentialHeightFog::HasHeightFog()) {
			const float4 fog = ExponentialHeightFog::GetHeightFogOfColor(position, SharedData::GetWorldEyePosition(eyeIndex), fogColor, false, 0.0.xxxx, true);
			result.luminance = ColorManagement::SceneToLinear(fog.rgb) * (fog.a * ExponentialHeightFog::GetMediumFogFade());
			result.transmittance = 1.0 - fog.a;
		}
#endif
		return result;
	}

	ViewAtmosphere::Medium SampleHeightMedium(float3 position, float2 screenUV, uint eyeIndex, SamplerState samplerState)
	{
		float3 fogColor = 0.0;
#ifdef EXP_HEIGHT_FOG
		const bool hasFog = SharedData::exponentialHeightFogSettings.enabled &&
		                    (HasGrids() ? SharedData::exponentialHeightFogSettings.distanceHazeMaxOpacity > 0.0 : dot(position, position) > 1e-8 && ExponentialHeightFog::HasHeightFog());
		[branch] if (hasFog)
			fogColor = ExponentialHeightFog::GetInscatteringColor(position, length(position), 0.0.xxx);
#endif
		return SampleHeightMediumOfColor(position, screenUV, eyeIndex, samplerState, fogColor);
	}

	static const float CloudFadeMeters = 40.0;

	/** @brief How much of a cloud is in front of a point: it fades in over the stretch past the cloud's depth. */
	float GetCloudVisibility(float distance, float cloudDistance)
	{
		return saturate((distance - cloudDistance) * GAME_UNIT_TO_M / CloudFadeMeters);
	}

#ifdef PHYSICAL_SKY
	struct CloudLayer
	{
		float3 luminance;
		float transmittance;
		float distance;
	};

	/** @brief The main view's clouds in front of position, clear where there are none. For the parameters see SampleViewMedium. */
	CloudLayer SampleCloudLayer(float3 position, float2 screenUV, uint eyeIndex, SamplerState samplerState, bool fullCloudRay, float cloudFadeShare)
	{
		CloudLayer layer;
		layer.luminance = 0.0;
		layer.transmittance = 1.0;
		layer.distance = 0.0;
		if (!SharedData::physSkyData.enabled || !SharedData::physSkyData.enableVolumetricClouds)
			return layer;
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
		layer.distance = metadata.x * 1000.0 / GAME_UNIT_TO_M;
		const float distance = length(position);
		float visibility = 1.0;
		if (!fullCloudRay)
			visibility = cloudFadeShare > 0.0 ? saturate(0.5 + (distance - layer.distance) / max(cloudFadeShare * layer.distance, 1e-3)) :
			                                    GetCloudVisibility(distance, layer.distance);
		const float4 cloud = PhysSky::TexVolLum.SampleLevel(samplerState, sampleUv, 0);
		precise float cloudT = (1.0 - visibility) + visibility * PhysSky::TexVolTr.SampleLevel(samplerState, sampleUv, 0);
		layer.transmittance = cloudT;
		layer.luminance = cloud.rgb * visibility;
		return layer;
	}
#endif

#ifdef MEDIUM_REMOVE_FRONT
	/** @brief What is left of a ray's medium behind its front part, for a color over which that front part is composited later. */
	ViewAtmosphere::Medium RemoveFront(ViewAtmosphere::Medium medium, ViewAtmosphere::Medium front)
	{
		// Where the front is opaque it hides the color anyway, so skip the division
		const float3 seen = step(EPSILON_DIVISION_COARSE, front.transmittance);
		const float3 frontT = max(front.transmittance, EPSILON_DIVISION_COARSE);
		medium.transmittance = lerp(1.0, saturate(medium.transmittance / frontT), seen);
		medium.luminance = seen * max(medium.luminance - front.luminance, 0.0) / frontT;
		return medium;
	}

	/** @brief What is left of a cloud, as seen in front of a point at distance, without the part in front of frontDistance. */
	ViewAtmosphere::Medium RemoveFrontCloud(ViewAtmosphere::Medium cloud, float cloudDistance, float distance, float frontDistance)
	{
		// The cloud already holds the fade at distance
		const float share = saturate(GetCloudVisibility(frontDistance, cloudDistance) / max(GetCloudVisibility(distance, cloudDistance), EPSILON_DIVISION));
		ViewAtmosphere::Medium front;
		front.transmittance = lerp(1.0, cloud.transmittance, share);
		front.luminance = cloud.luminance * share;
		return RemoveFront(cloud, front);
	}

	/** @brief SampleViewMedium of position without its part up to frontShare of the way, which is composited later. previousUV is where the frame before showed it: its clouds are the newest there are. */
	ViewAtmosphere::Medium SampleViewMediumBehind(float3 position, float frontShare, float2 previousUV, uint eyeIndex, SamplerState samplerState, bool fadeSource)
	{
		const float distance = length(position);
		float3 shares = float3(frontShare, 1.0, 1.0);
		uint count = 2;
#	ifdef PHYSICAL_SKY
		const CloudLayer cloud = SampleCloudLayer(position, previousUV, eyeIndex, samplerState, false, 0.0);
		shares.z = max(min(cloud.distance, distance) / max(distance, EPSILON_DIVISION), frontShare);
		// The cloud in front of the surface is composited later too
		ViewAtmosphere::Medium cloudBehind;
		cloudBehind.transmittance = cloud.transmittance;
		cloudBehind.luminance = cloud.luminance;
		cloudBehind = RemoveFrontCloud(cloudBehind, cloud.distance, distance, distance * frontShare);
		count = cloudBehind.transmittance.x < 1.0 ? 3 : 2;
#	endif
		// A ray has one color, but for the game's own fog, whose color goes with the distance. FXC pastes the color for each place that asks for it.
		float3 colors[3] = { 0.0.xxx, 0.0.xxx, 0.0.xxx };
		uint i;
#	ifdef EXP_HEIGHT_FOG
		const bool followsDistance = SharedData::exponentialHeightFogSettings.useVanillaFogSettings != 0;
		[branch] if (SharedData::exponentialHeightFogSettings.enabled)
		{
			[loop] for (i = 0; i < 3; ++i)
				colors[i] = ExponentialHeightFog::GetWeatherFogColor(distance * shares[i], 0.0.xxx);
			const float3 rest = ExponentialHeightFog::GetInscatteringColorOfWeather(position, distance, colors[1]) - (followsDistance ? colors[1] : 0.0);
			[loop] for (i = 0; i < 3; ++i)
				colors[i] = rest + (followsDistance ? colors[i] : 0.0);
		}
#	endif
		ViewAtmosphere::Medium parts[3] = { ViewAtmosphere::Identity(), ViewAtmosphere::Identity(), ViewAtmosphere::Identity() };
		[loop] for (i = 0; i < count; ++i)
			parts[i] = SampleHeightMediumOfColor(position * shares[i], previousUV, eyeIndex, samplerState, colors[i]);
		ViewAtmosphere::Medium medium = parts[1];
#	ifdef EXP_HEIGHT_FOG
		if (fadeSource && SharedData::exponentialHeightFogSettings.enabled)
			medium.transmittance *= ExponentialHeightFog::GetMediumFogFade();
#	endif
#	ifdef PHYSICAL_SKY
		if (count == 3) {
			medium.luminance = lerp(parts[2].luminance, medium.luminance, cloudBehind.transmittance) + parts[2].transmittance * cloudBehind.luminance;
			medium.transmittance *= cloudBehind.transmittance;
		}
#	endif
		return RemoveFront(medium, parts[0]);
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
		if (fullCloudRay && HasGrids())
			position = normalize(position) * ViewAtmosphere::Data[0].grids[2].depth.y;
		ViewAtmosphere::Medium medium = SampleHeightMedium(position, screenUV, eyeIndex, samplerState);
#if defined(EXP_HEIGHT_FOG) && !defined(MULTBLEND) && !defined(MULTBLEND_DECAL)
		if (fadeSource && SharedData::exponentialHeightFogSettings.enabled)
			medium.transmittance *= ExponentialHeightFog::GetMediumFogFade();
#endif

#ifdef PHYSICAL_SKY
		const CloudLayer cloud = SampleCloudLayer(position, screenUV, eyeIndex, samplerState, fullCloudRay, cloudFadeShare);
		if (cloud.transmittance >= 1.0)
			return medium;

		const float distance = length(position);
		const ViewAtmosphere::Medium front = SampleHeightMedium(position * (min(cloud.distance, distance) / max(distance, 1e-6)), screenUV, eyeIndex, samplerState);
		medium.luminance = lerp(front.luminance, medium.luminance, cloud.transmittance) + front.transmittance * cloud.luminance;
		medium.transmittance *= cloud.transmittance;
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
