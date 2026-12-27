#include "Common/Color.hlsli"
#include "Common/IlluminationHit.hlsli"
#include "Common/GBuffer.hlsli"
#include "Common/NativeWaterWaves.hlsli"
#include "Common/PreExposure.hlsli"
#include "Common/MotionBlur.hlsli"
#include "Common/RaytracedIllumination.hlsli"

Texture2D<float3> MainTexture : register(t0);
Texture2D<unorm float3> NormalGlossTexture : register(t1);
Texture2D<float3> ReflectanceTexture : register(t2);
#if defined(TERRAIN_BLENDING)
Texture2D<float> DepthTexture : register(t3);
#else
Texture2D<SCENE_DEPTH_FORMAT> DepthTexture : register(t3);
#endif
Texture2D<uint> ReceiverDepth : register(t4);
Texture2D<unorm float3> AlbedoTexture : register(t5);
Texture2D<float2> MotionTexture : register(t6);
RWTexture2DArray<float4> Receivers : register(u0);
RWTexture2DArray<uint> RadianceCache : register(u1);

// The extra row is outside the hashed cache and travels over the same DX11 capture fence.
void CaptureLighting(uint column)
{
	float3 value;
	if (column < kHitAmbientAxes) {
		const uint component = column / 2;
		const float3 axis = float3(component == 0, component == 1, component == 2) * ((column & 1u) ? -1.0f : 1.0f);
		value = Color::IrradianceToLinear(Color::Ambient(max(0, SharedData::GetAmbient(axis))));
	} else if (column == kHitAmbientAxes) {
		value = SharedData::DirLightDirection.xyz;
	} else {
		const float scale = SharedData::linearLightingSettings.enableLinearLighting && !SharedData::linearLightingSettings.isDirLightLinear ?
		                        SharedData::linearLightingSettings.dirLightMult : 1.0f;
		value = Color::IrradianceToLinear(Color::DirectionalLight(max(0, SharedData::DirLightColor.rgb) / max(scale, EPSILON_DIVISION),
			SharedData::linearLightingSettings.isDirLightLinear) * scale);
	}
	if (!all(isfinite(value)))
		value = 0;
	[unroll] for (uint channel = 0; channel < 3; ++channel)
		RadianceCache[uint3(column, kIlluminationCacheSide, channel)] = asuint(value[channel]);
}

void RememberRadiance(float3 world, float3 radiance)
{
	const uint key = RaytracedIllumination::CacheKey(world);
	const uint2 cell = RaytracedIllumination::CachePixel(key);
	const uint stamp = SharedData::FrameCountAlwaysActive + 1u;
	uint previous;
	InterlockedExchange(RadianceCache[uint3(cell, 0)], stamp, previous);
	if (previous == stamp)
		return;
	RadianceCache[uint3(cell, 1)] = key;
	RadianceCache[uint3(cell, 2)] = f32tof16(radiance.x) | (f32tof16(radiance.y) << 16);
	RadianceCache[uint3(cell, 3)] = f32tof16(radiance.z);
}

float4 WaterReceiver(float3 position, float3 eye)
{
	const float height = SharedData::GetWaterData(position).w;
	if (height <= WATER_HEIGHT_NO_TILE_SENTINEL || eye.z <= height || position.z >= height)
		return 0;
	const float3 plane = lerp(eye, position, (eye.z - height) / (eye.z - position.z));
	if (SharedData::GetWaterData(plane).w != height)
		return 0;
	const float2 world = plane.xy + FrameBuffer::CameraPosAdjust[0].xy;
	// Zero means the segment did not cross water. Preserve sea level within the half-float tolerance.
	const float minNormalHalf = 0.00006103515625f;
	return float4(NativeWaterNormal(world, length(plane - eye), SharedData::Timer), height == 0 ? minNormalHalf : height);
}

float4 MotionDepth(float3 position)
{
	const float3 previous = position + (FrameBuffer::CameraPosAdjust[0].xyz - FrameBuffer::CameraPreviousPosAdjust[0].xyz);
	const float4 previousClip = mul(FrameBuffer::CameraPreviousViewProjUnjittered[0], float4(previous, 1));
	const float4 previousView = mul(FrameBuffer::CameraProjUnjitteredInverse[0], previousClip);
	const float depth = mul(FrameBuffer::CameraView[0], float4(position, 1)).z;
	const float4 value = float4(MotionBlur::GetSSMotionVector(float4(position, 1), float4(previous, 1)),
		depth, abs(previousView.w) > EPSILON_DIVISION_FINE ? previousView.z / previousView.w - depth : 0);
	return all(isfinite(value)) && all(abs(value) < RaytracedIllumination::kMaxDistance) ? value : 0;
}

[numthreads(kIlluminationGroup, kIlluminationGroup, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
	if (id.y == 0 && id.x < kHitLightVectors)
		CaptureLighting(id.x);
	uint width, height, layers;
	Receivers.GetDimensions(width, height, layers);
	if (any(id.xy >= uint2(width, height)))
		return;

	const uint2 pixel = id.xy * kIlluminationScale;
	const float depth = DepthTexture[pixel];
	// Match the rounded world viewport used by the primary traversal and DXR ray generation.
	const float2 extent = max(1.0f, floor(SharedData::BufferDim.xy * FrameBuffer::DynamicResolutionParams1.xy + 0.5f));
	const float2 uv = (pixel + 0.5f) / extent;
	const float4 projected = mul(FrameBuffer::CameraViewProjInverse[0], float4(uv * float2(2, -2) + float2(-1, 1), depth, 1));
	const float3 eye = mul(FrameBuffer::CameraViewInverse[0], float4(0, 0, 0, 1)).xyz;
	float4 outgoing = 0, surface = 0, water = 0;
	float4 diffuse = 0, specular = 0, motion = 0, waterMotion = 0;
	if (depth != FrameBuffer::FarPlaneDepth() && abs(projected.w) > EPSILON_DIVISION_FINE) {
		float3 position = projected.xyz / projected.w;
		float distanceToEye = length(position - eye);
		// An unbound SRV or a missed primary ray yields zero and keeps raster depth.
		const float primary = asfloat(ReceiverDepth.Load(int3(id.xy, 0)));
		// Alpha holes and raster-only meshes can put the first visible surface in front of the TLAS hit.
		const float kAgreementFloor = 2.0f;
		const float kAgreementSlope = 0.003f;
		const bool reuseHit = abs(primary) > 0 && distanceToEye > 0 &&
		                    abs(abs(primary) - distanceToEye) <= max(kAgreementFloor, distanceToEye * kAgreementSlope);
		if (reuseHit) {
			position = eye + (position - eye) * (abs(primary) / distanceToEye);
			distanceToEye = abs(primary);
		}
		const float3 encoded = NormalGlossTexture[pixel];
		const float3 normal = mul(FrameBuffer::CameraViewInverse[0], float4(GBuffer::DecodeNormal(encoded.xy), 0)).xyz;
		const float3 radiance = Color::SceneGammaToLinear(PreExposure::Decode(MainTexture[pixel]));
		if (distanceToEye > 0 && distanceToEye < RaytracedIllumination::kMaxDistance &&
			all(isfinite(radiance)) && all(isfinite(normal)) && dot(normal, normal) > EPSILON_LENGTH_SQ_DEGENERATE) {
			static const float kMaxBounceRadiance = 32.0f;
			outgoing = float4(clamp(radiance, 0, kMaxBounceRadiance), distanceToEye);
			surface = float4(normalize(normal), any(ReflectanceTexture[pixel] > 0) ? encoded.z : -1.0f);
			water = WaterReceiver(position, eye);
			if (layers >= kIlluminationRRInputLayers) {
				const float4 guide = MotionDepth(position);
				const float2 mv = MotionTexture[pixel];
				motion.xy = all(isfinite(mv)) && all(abs(mv) <= 1) ? mv : guide.xy;
				motion.z = guide.z - f16tof32(f32tof16(guide.z));
				diffuse = float4(saturate(Color::IrradianceToLinear(AlbedoTexture[pixel] / Color::PBRLightingScale)), guide.z);
				specular = float4(saturate(ReflectanceTexture[pixel]), guide.w);
				if (water.w != 0 && position.z < eye.z)
					waterMotion = MotionDepth(lerp(eye, position, (water.w - eye.z) / (position.z - eye.z)));
				motion.w = waterMotion.z - f16tof32(f32tof16(waterMotion.z));
			}
			// Store the half-float residual in the redundant positive wave-normal Z channel.
			water.z = distanceToEye - f16tof32(f32tof16(distanceToEye));
			if (reuseHit && primary > 0)
				RememberRadiance(position + FrameBuffer::CameraPosAdjust[0].xyz, outgoing.rgb);
		}
	}
	Receivers[uint3(id.xy, RaytracedIllumination::kRadiance)] = outgoing;
	Receivers[uint3(id.xy, RaytracedIllumination::kSurface)] = surface;
	Receivers[uint3(id.xy, RaytracedIllumination::kWater)] = water;
	if (layers >= kIlluminationRRInputLayers) {
		Receivers[uint3(id.xy, RaytracedIllumination::kDiffuseDepth)] = diffuse;
		Receivers[uint3(id.xy, RaytracedIllumination::kSpecularDepthDelta)] = specular;
		Receivers[uint3(id.xy, RaytracedIllumination::kMotion)] = motion;
		Receivers[uint3(id.xy, RaytracedIllumination::kWaterMotionDepth)] = waterMotion;
	}
}
