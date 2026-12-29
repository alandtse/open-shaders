#define DIRECT_LIGHTING_CONSUMER
#include "Common/Color.hlsli"
#include "Common/DirectLighting.hlsli"
#include "Common/GBuffer.hlsli"
#include "Common/IlluminationHit.hlsli"
#include "Common/MotionBlur.hlsli"
#include "Common/NativeShoreWave.hlsli"
#include "Common/NativeWaterWaves.hlsli"
#include "Common/PreExposure.hlsli"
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

struct WaterArea
{
	float4 bounds;
	float4 plane;
};

cbuffer LocalWater : register(b0)
{
	uint WaterAreaCount, WaterEnabled;
	float WaterLower, WaterUpper;
	WaterArea WaterAreas[kIlluminationWaterAreas];
};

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
		                        SharedData::linearLightingSettings.dirLightMult :
		                        1.0f;
		value = Color::IrradianceToLinear(Color::DirectionalLight(max(0, SharedData::DirLightColor.rgb) / max(scale, EPSILON_DIVISION),
											  SharedData::linearLightingSettings.isDirLightLinear) *
										  scale);
		value *= SharedData::HasDirectionalShadows ? 1.0f : DirectLighting::AuthoredFill();
	}
	if (!all(isfinite(value)))
		value = 0;
	[unroll] for (uint channel = 0; channel < 3; ++channel)
		RadianceCache[uint3(column, kIlluminationCacheSide, channel)] = asuint(value[channel]);
}

void RememberRadiance(float3 world, float3 radiance, float3 normal)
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
	RadianceCache[uint3(cell, 3)] = f32tof16(radiance.z) | RaytracedIllumination::PackCacheNormal(normal);
}

void IntersectWaterTile(float3 eye, float3 direction, float height, inout float nearest)
{
	if (height <= WATER_HEIGHT_NO_TILE_SENTINEL || eye.z <= height)
		return;
	const float t = (height - eye.z) / direction.z;
	if (t < nearest && SharedData::GetWaterData(eye + direction * t).w == height)
		nearest = t;
}

float4 WaterReceiver(float3 eye, float3 direction, float opaqueDistance, out float3 plane)
{
	plane = 0;
	if (direction.z >= -EPSILON_DIVISION)
		return 0;
	const float limit = opaqueDistance > 0 ? min(opaqueDistance, RaytracedIllumination::kMaxDistance) : RaytracedIllumination::kMaxDistance;
	float distanceToWater = limit;
	const float3 camera = eye + FrameBuffer::CameraPosAdjust[0].xyz;
	const uint areaCount = camera.z > WaterLower && camera.z + direction.z * limit < WaterUpper ? WaterAreaCount : 0;
	[loop] for (uint i = 0; i < areaCount; ++i)
	{
		const WaterArea area = WaterAreas[i];
		const float denominator = dot(direction, area.plane.xyz);
		if (abs(denominator) < EPSILON_DIVISION)
			continue;
		const float t = (area.plane.w - dot(camera, area.plane.xyz)) / denominator;
		if (t <= 0 || t >= distanceToWater)
			continue;
		const float2 delta = camera.xy - area.bounds.xy + direction.xy * t;
		const bool inside = area.bounds.w < 0 ? dot(delta, delta) <= area.bounds.z * area.bounds.z : all(abs(delta) <= area.bounds.zw);
		if (inside)
			distanceToWater = t;
	}
	// A shore or cliff behind the water may belong to a dry cell.
	const float localHeight = SharedData::GetWaterData(eye).w;
	IntersectWaterTile(eye, direction, localHeight, distanceToWater);
	if (opaqueDistance > 0) {
		const float farHeight = SharedData::GetWaterData(eye + direction * opaqueDistance).w;
		if (farHeight != localHeight)
			IntersectWaterTile(eye, direction, farHeight, distanceToWater);
	}
	if (distanceToWater >= limit)
		return 0;
	plane = eye + direction * distanceToWater;
	const float height = plane.z;
	const float2 world = plane.xy + FrameBuffer::CameraPosAdjust[0].xy;
	// Zero means the segment did not cross water. Preserve sea level within the half-float tolerance.
	const float minNormalHalf = 0.00006103515625f;
	const float mirror = saturate(SharedData::lightLimitFixSettings.WaterReflectionStrength);
	const float amplitude = SharedData::csUtilitySettings.waterWaveAmplitude;
	const float2 slope = mirror == 1 || amplitude == 0 ? 0 : NativeWaterNormal(world, distanceToWater, SharedData::Timer, amplitude).xy;
	float2 normal = slope * (1 - mirror);
	// Keep the base height as a stable plane identifier while steering the ray along the raised surface.
	[branch] if (ShoreControls.x > 0)
	{
		float2 gradient;
		const float lift = NativeShoreWave::Lift(plane + FrameBuffer::CameraPosAdjust[0].xyz, SharedData::Timer, gradient);
		if (lift > 0)
			normal = normalize(float3(normal - gradient, 1)).xy;
	}
	return float4(normal, 0, abs(height) < minNormalHalf ? minNormalHalf : height);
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

/** @brief How much a moving surface shifts on screen like the still room does. Zero when it travels with the camera. */
float RoomShare(float2 motion, float2 roomMotion, float2 extent)
{
	static const float kMinRoomPixels = 0.5f;
	const float2 room = roomMotion * extent;
	const float lengthSquared = dot(room, room);
	return lengthSquared < kMinRoomPixels * kMinRoomPixels ? 0 : saturate(dot(motion * extent, room) / lengthSquared);
}

[numthreads(kIlluminationGroup, kIlluminationGroup, 1)] void main(uint3 id : SV_DispatchThreadID) {
	if (id.y == 0 && id.x < kHitLightVectors)
		CaptureLighting(id.x);
	uint width, height, layers;
	Receivers.GetDimensions(width, height, layers);
	if (any(id.xy >= uint2(width, height)))
		return;

	const uint2 pixel = id.xy;
	uint primaryWidth, primaryHeight;
	ReceiverDepth.GetDimensions(primaryWidth, primaryHeight);
	const bool rasterAO = primaryWidth == 0;
	const float primary = asfloat(ReceiverDepth.Load(int3(pixel, 0)));
	const float depth = DepthTexture[pixel];
	const bool rasterHit = depth != FrameBuffer::FarPlaneDepth() && depth >= 0 && depth <= 1;
	// Match the rounded world viewport used by the primary traversal and DXR ray generation.
	const float2 extent = max(1.0f, floor(SharedData::BufferDim.xy * FrameBuffer::DynamicResolutionParams1.xy + 0.5f));
	const float2 uv = (pixel + 0.5f) / extent;
	const float4 projected = mul(FrameBuffer::CameraViewProjInverse[0], float4(uv * float2(2, -2) + float2(-1, 1), rasterHit ? depth : 0.5f, 1));
	const float3 eye = mul(FrameBuffer::CameraViewInverse[0], float4(0, 0, 0, 1)).xyz;
	float4 outgoing = 0, surface = 0, water = 0;
	float4 diffuse = 0, specular = 0, motion = 0, waterMotion = 0;
	const bool traceWater = WaterEnabled && !rasterAO && SharedData::lightLimitFixSettings.WaterReflectionStrength > 0;
	if ((rasterHit || traceWater) && abs(projected.w) > EPSILON_DIVISION_FINE) {
		const float3 cameraRay = projected.xyz / projected.w - eye;
		const float rasterDistance = rasterHit ? length(cameraRay) : 0;
		// Traced characters trail the drawn pose, so a mismatched pixel is lit from the surface that was drawn.
		const bool untraced = !rasterAO && rasterHit && !IlluminationReceiver::Matches(rasterDistance, abs(primary));
		const float distanceToEye = rasterAO || untraced ? rasterDistance : abs(primary);
		const bool moving = primary < 0 || untraced;
		const bool opaque = rasterHit && IlluminationReceiver::Matches(rasterDistance, distanceToEye);
		const float3 incident = normalize(cameraRay);
		const float3 position = eye + incident * distanceToEye;
		if (traceWater) {
			float3 plane;
			const float limit = rasterHit && distanceToEye > 0 ? min(rasterDistance, distanceToEye) : max(rasterDistance, distanceToEye);
			water = WaterReceiver(eye, incident, limit, plane);
			if (water.w != 0 && layers >= kIlluminationRRInputLayers) {
				waterMotion = MotionDepth(plane);
				motion.w = waterMotion.z - f16tof32(f32tof16(waterMotion.z));
			}
		}
		const float3 encoded = NormalGlossTexture[pixel];
		const float3 normal = mul(FrameBuffer::CameraViewInverse[0], float4(GBuffer::DecodeNormal(encoded.xy), 0)).xyz;
		const float3 radiance = Color::SceneGammaToLinear(PreExposure::Decode(MainTexture[pixel]));
		if (opaque && distanceToEye < RaytracedIllumination::kMaxDistance &&
			all(isfinite(radiance)) && all(isfinite(normal)) && dot(normal, normal) > EPSILON_LENGTH_SQ_DEGENERATE) {
			static const float kMaxBounceRadiance = 32.0f;
			outgoing = float4(clamp(radiance, 0, kMaxBounceRadiance), distanceToEye);
			const uint controls = SharedData::lightLimitFixSettings.ReflectionControls;
			const float3 reflectance = ReflectanceTexture[pixel];
			const float gloss = any(reflectance > 0) ? RaytracedIllumination::ReflectionGloss(encoded.z, controls) : 0;
			const float weight = RaytracedIllumination::OpaqueReflectionWeight(reflectance, gloss, controls);
			// A negative value skips the reflection ray while retaining the roughness guide for diffuse GI.
			surface = float4(normalize(normal), weight > 0 ? gloss : -1.0f - gloss);
			if (layers >= kIlluminationRRInputLayers) {
				float4 guide = MotionDepth(position);
				const float2 mv = MotionTexture[pixel];
				motion.xy = all(isfinite(mv)) && all(abs(mv) <= 1) ? mv : guide.xy;
				// The room's depth change would reject the history of a character running along with the camera.
				if (moving)
					guide.w *= RoomShare(motion.xy, guide.xy, extent);
				motion.z = guide.z - f16tof32(f32tof16(guide.z));
				diffuse = float4(saturate(Color::IrradianceToLinear(AlbedoTexture[pixel] / Color::PBRLightingScale)), guide.z);
				specular = float4(saturate(reflectance), guide.w);
			}
			// Store the half-float residual in the redundant positive wave-normal Z channel.
			water.z = distanceToEye - f16tof32(f32tof16(distanceToEye));
			if (water.w == 0)
				water.xy = float2(untraced, moving);
			if (primary > 0 && !untraced)
				RememberRadiance(position + FrameBuffer::CameraPosAdjust[0].xyz, outgoing.rgb, surface.xyz);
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
