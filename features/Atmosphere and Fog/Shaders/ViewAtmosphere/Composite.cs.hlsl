#define COMPUTESHADER
#define PS_SKY_SAMPLERS
#define MEDIUM_COMPOSITE
SamplerState SampColorSampler : register(s0);
#include "Common/SharedData.hlsli"
#ifdef PHYSICAL_SKY
#	include "PhysicalSky/Common.hlsli"
#endif
#ifdef EXP_HEIGHT_FOG
#	include "ExponentialHeightFog/ExponentialHeightFog.hlsli"
#endif
#ifdef EXTENDED_HORIZON
#	include "Common/ExtendedHorizon.hlsli"
#endif
#include "Common/ViewMedium.hlsli"

Texture2D<float> TexMediumDepth : register(t40);
Texture2D<float> TexPreWaterDepth : register(t42);
RWTexture2D<float4> MainRW : register(u0);

[numthreads(8, 8, 1)] void main(uint2 pixel : SV_DispatchThreadID) {
	uint2 size;
	MainRW.GetDimensions(size.x, size.y);
	const uint2 activeSize = uint2(clamp(float2(size) * FrameBuffer::DynamicResolutionParams1.xy, 1.0, float2(size)));
	if (any(pixel >= activeSize))
		return;
	const Stereo::EyeUV eye = Stereo::UnpackEyeUV(FrameBuffer::GetDynamicResolutionUnadjustedScreenPosition((float2(pixel) + 0.5) / float2(size)));
	const float depth = TexMediumDepth[pixel];
#ifdef EXTENDED_HORIZON
	const bool fullCloudRay = ExtendedHorizon::Enabled() ? FrameBuffer::ToStandardDepth(depth) > ExtendedHorizon::SkyDepthThreshold : FrameBuffer::ToStandardDepth(depth) >= 1.0 - 1e-6;
#else
	const bool fullCloudRay = FrameBuffer::ToStandardDepth(depth) >= 1.0 - 1e-6;
#endif
	float4 position = mul(FrameBuffer::CameraViewProjInverse[eye.index], float4(eye.uv * float2(2, -2) + float2(-1, 1), depth, 1));
	position.xyz /= position.w;
#ifdef EXTENDED_HORIZON
	if (ExtendedHorizon::Enabled() && fullCloudRay && !ViewAtmosphere::Enabled()) {
		const float skyRayLength = length(position.xyz);
		position.xyz *= max(skyRayLength, SharedData::extendedHorizonSettings.farWaterDistance) / max(skyRayLength, 1e-4);
	}
#endif
	float4 color = MainRW[pixel];
	// The world target is still gamma encoded here under linear lighting.
	float3 sceneColor = PreExposure::Decode(color.rgb);
	if (ENABLE_LL)
		sceneColor = Color::SceneGammaToLinear(sceneColor);
	bool fadeSource = false;
#ifdef EXP_HEIGHT_FOG
	if (SharedData::exponentialHeightFogSettings.enabled && SharedData::exponentialHeightFogSettings.respectVanillaFogFade && !fullCloudRay)
		fadeSource = !FrameBuffer::IsNearerDepth(depth, TexPreWaterDepth[pixel]);
#endif
	sceneColor = ViewMedium::CompositeViewMedium(sceneColor, position.xyz, eye.uv, eye.index, SampColorSampler, fullCloudRay, fadeSource);
	if (ENABLE_LL)
		sceneColor = Color::SceneLinearToGamma(sceneColor);
	color.rgb = PreExposure::Encode(sceneColor);
	MainRW[pixel] = color;
}
