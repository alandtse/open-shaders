#define DIRECT_LIGHTING_CONSUMER
#define RAYTRACED_ILLUMINATION 1
#include "Common/Color.hlsli"
#include "Common/DirectLighting.hlsli"
#include "Common/GBuffer.hlsli"
#include "Common/IlluminationHit.hlsli"
#include "Common/IlluminationMaterialFlags.hlsli"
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
Texture2D<uint4> ReceiverControls : register(t5);
Texture2D<float2> MotionTexture : register(t6);
Texture2D<unorm float3> OpaqueAlbedo : register(t7);
Texture2D<float3> OpaqueMasks : register(t8);
Texture2D<unorm float2> OpaqueMasks2 : register(t9);
Texture2D<float3> OpaqueSpecular : register(t10);
RWTexture2DArray<float4> Receivers : register(u0);
RWTexture2DArray<uint> RadianceCache : register(u1);

struct WaterArea
{
	float4 bounds;
	float4 plane;
};

cbuffer ReceiverCamera : register(b3)
{
	row_major float4x4 PrimaryInverseViewProjection;
	row_major float4x4 PrimaryView;
	row_major float4x4 CurrentClip, PreviousClip, InverseProjection;
	float4 PrimaryAdjust, PreviousAdjust, PrimaryEye;
	uint4 WaterTiles[kWaterTileCount / 4];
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
	static const float kCacheAgreement = 0.125f;
	static const float kCacheFloor = 0.0625f;
	bool stable = false;
	[branch] if (previous != 0 && previous + 1u == stamp && RadianceCache[uint3(cell, 1)] == key) {
		const uint rg = RadianceCache[uint3(cell, 2)];
		const uint b = RadianceCache[uint3(cell, 3)];
		const float3 prior = float3(f16tof32(rg), f16tof32(rg >> 16), f16tof32(b));
		stable = all(abs(prior - radiance) <= kCacheAgreement * max(kCacheFloor, radiance)) &&
		         RaytracedIllumination::PackCacheNormal(normal) == (b & ~(RaytracedIllumination::kStableRadiance | 0xffffu));
	}
	RadianceCache[uint3(cell, 1)] = key;
	RadianceCache[uint3(cell, 2)] = f32tof16(radiance.x) | (f32tof16(radiance.y) << 16);
	RadianceCache[uint3(cell, 3)] = f32tof16(radiance.z) | RaytracedIllumination::PackCacheNormal(normal) |
		(stable ? RaytracedIllumination::kStableRadiance : 0u);
}

void IntersectWaterTile(float3 eye, float3 direction, float height, inout float nearest)
{
	if (height <= WATER_HEIGHT_NO_TILE_SENTINEL || eye.z <= height)
		return;
	const float t = (height - eye.z) / direction.z;
	if (t < nearest && SharedData::GetWaterData(eye + direction * t).w == height)
		nearest = t;
}

float4 WaterReceiver(float3 eye, float3 direction, float opaqueDistance, float2 uv, out float3 plane)
{
	plane = 0;
	if (direction.z >= -EPSILON_DIVISION)
		return 0;
	const float limit = opaqueDistance > 0 ? min(opaqueDistance, RaytracedIllumination::kMaxDistance) : RaytracedIllumination::kMaxDistance;
	float distanceToWater = limit;
	const float3 camera = eye + PrimaryAdjust.xyz;
	const uint2 tile = min(uint2(uv * kWaterTileAxis), kWaterTileAxis - 1u);
	const uint index = tile.x + kWaterTileAxis * tile.y;
	uint mask = WaterAreaCount && camera.z > WaterLower && camera.z + direction.z * limit < WaterUpper ?
		WaterTiles[index / 4u][index % 4u] : 0u;
	[loop] while (mask != 0u)
	{
		const uint i = firstbitlow(mask);
		mask &= mask - 1u;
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
	const float2 world = plane.xy + PrimaryAdjust.xy;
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
		const float lift = NativeShoreWave::Lift(plane + PrimaryAdjust.xyz, SharedData::Timer, gradient);
		if (lift > 0)
			normal = normalize(float3(normal - gradient, 1)).xy;
	}
	return float4(normal, 0, abs(height) < minNormalHalf ? minNormalHalf : height);
}

float4 MotionDepth(float3 position)
{
	const float3 previous = position + (PrimaryAdjust.xyz - PreviousAdjust.xyz);
	const float4 previousClip = mul(PreviousClip, float4(previous, 1));
	const float4 previousView = mul(InverseProjection, previousClip);
	const float depth = mul(PrimaryView, float4(position, 1)).z;
	const float4 currentClip = mul(CurrentClip, float4(position, 1));
	const float2 stationaryMotion = float2(-0.5f, 0.5f) * (currentClip.xy / currentClip.w - previousClip.xy / previousClip.w);
	const float4 value = float4(stationaryMotion,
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
	const uint4 controls = ReceiverControls[uint2(0, 0)];
	const bool needRadiance = (controls.x & (kHitGI | kHitReflection | kMaterialControl)) != 0;
	if (needRadiance && id.y == 0 && id.x < kHitLightVectors)
		CaptureLighting(id.x);
	if (needRadiance && !any(id.xy)) {
		RadianceCache[uint3(0, kIlluminationCacheSide, 3)] = SharedData::lightLimitFixSettings.ReflectionControls;
		RadianceCache[uint3(1, kIlluminationCacheSide, 3)] = controls.x >> kMaterialViewShift;
		RadianceCache[uint3(2, kIlluminationCacheSide, 3)] = asuint(DirectLighting::IsActive() ? DirectLighting::MicroShadowStrength() : 0.0f);
		RadianceCache[uint3(4, kIlluminationCacheSide, 3)] = SharedData::extendedTranslucencySettings.MaterialModel;
		RadianceCache[uint3(5, kIlluminationCacheSide, 3)] = asuint(SharedData::extendedTranslucencySettings.Reduction);
		RadianceCache[uint3(6, kIlluminationCacheSide, 3)] = asuint(SharedData::extendedTranslucencySettings.Softness);
		RadianceCache[uint3(7, kIlluminationCacheSide, 3)] = asuint(SharedData::extendedTranslucencySettings.Strength);
		RadianceCache[uint3(3, kIlluminationCacheSide, 3)] =
			(SharedData::extendedMaterialSettings.EnableParallax ? kMaterialParallax : 0u) |
			(SharedData::extendedMaterialSettings.EnableComplexMaterial ? kMaterialComplex : 0u) |
			(SharedData::extendedMaterialSettings.EnableHeightBlending ? kMaterialHeightBlend : 0u) |
			(SharedData::extendedMaterialSettings.EnableShadows ? kMaterialHeightShadows : 0u) |
			(SharedData::extendedMaterialSettings.EnableParallaxWarpingFix ? kMaterialWarpingFix : 0u) |
			(SharedData::extendedMaterialSettings.EnableTerrainParallax ? kMaterialTerrainParallax : 0u);
	}
	uint width, height, layers;
	Receivers.GetDimensions(width, height, layers);
	if (any(id.xy >= uint2(width, height)))
		return;

	const uint2 pixel = id.xy;
	const float primary = asfloat(ReceiverDepth.Load(int3(pixel, 0)));
	const float distanceToEye = isfinite(primary) ? abs(primary) : 0;
	const bool moving = primary < 0;
	const float depth = DepthTexture[pixel];
	const bool rasterHit = depth != FrameBuffer::FarPlaneDepth() && depth >= 0 && depth <= 1;
	// Match the rounded world viewport used by the primary traversal and DXR ray generation.
	const float2 extent = float2(width, height);
	const float2 uv = (pixel + 0.5f) / extent;
	const float2 clip = uv * float2(2, -2) + float2(-1, 1);
	const float4 mid = mul(PrimaryInverseViewProjection, float4(clip, 0.5f, 1));
	const float4 projected = mul(FrameBuffer::CameraViewProjInverse[0], float4(clip, depth, 1));
	const float3 eye = PrimaryEye.xyz;
	const float3 rasterEye = mul(FrameBuffer::CameraViewInverse[0], float4(0, 0, 0, 1)).xyz;
	float4 outgoing = 0, surface = 0, water = 0;
	if (distanceToEye > 0 && PrimaryEye.w > 0)
		surface.w = RaytracedIllumination::kMismatchedMaterial;
	// Keep the hit even if no compatible raster material can be attached.
	outgoing.a = distanceToEye < RaytracedIllumination::kMaxDistance ? distanceToEye : 0;
	float4 specular = 0, motion = 0, waterMotion = 0, lighting = 0;
	const bool traceWater = WaterEnabled && SharedData::lightLimitFixSettings.WaterReflectionStrength > 0;
	if ((distanceToEye > 0 || rasterHit || traceWater) && abs(mid.w) > EPSILON_DIVISION_FINE) {
		const float rasterDistance = rasterHit && abs(projected.w) > EPSILON_DIVISION_FINE ?
			length(projected.xyz / projected.w - rasterEye) : 0;
		// Raster data belongs to the material only when it describes the primary hit.
		const bool opaque = IlluminationReceiver::Matches(rasterDistance, distanceToEye);
		if (!opaque && (rasterHit || distanceToEye > 0))
			surface.w = RaytracedIllumination::kMismatchedMaterial;
		const float3 incident = normalize(mid.xyz / mid.w - eye);
		const float3 position = eye + incident * distanceToEye;
		if (traceWater) {
			float3 plane;
			water = WaterReceiver(eye, incident, distanceToEye, uv, plane);
			if (water.w != 0 && layers >= kIlluminationRRInputLayers) {
				waterMotion = MotionDepth(plane);
				motion.w = waterMotion.z - f16tof32(f32tof16(waterMotion.z));
			}
		}
		[branch] if (PrimaryEye.w > 0) {
			if (opaque && outgoing.a > 0) {
				const float3 encoded = NormalGlossTexture[pixel];
				const float3 radiance = needRadiance ? (Color::SceneGammaToLinear(PreExposure::Decode(MainTexture[pixel])) + PreExposure::Decode(OpaqueSpecular[pixel])) : 0;
				const float3 lobe = (controls.x & (kHitReflection | kMaterialControl)) ? clamp(ReflectanceTexture[pixel], 0, 65504.0f) : 0;
				const float peak = RaytracedIllumination::PeakChannel(lobe);
				if (all(isfinite(radiance)) && all(isfinite(encoded)) && isfinite(peak)) {
					outgoing.rgb = clamp(radiance, 0, 32.0f);
					surface = float4(encoded, peak);
					if (layers >= kIlluminationRRInputLayers) {
						motion.xy = MotionTexture[pixel];
						if (water.w == 0) {
							// Preserve the authored lobe, including PBR coats, wetness, eyes and hair.
							water.xy = lobe.rg;
							surface.w = lobe.b;
							const float skinAO = OpaqueMasks[pixel].x > 0 ? 1 - OpaqueMasks2[pixel].x : 1;
							const float3 inputAlbedo = OpaqueAlbedo[pixel] * skinAO;
							float overlay = OpaqueMasks[pixel].y;
							if (overlay >= kIlluminationVegetationMask && overlay <= kIlluminationVegetationMask + 1)
								overlay -= kIlluminationVegetationMask - kIlluminationDryMask;
							const bool marked = overlay >= kIlluminationDryMask && overlay <= kIlluminationBloodMask + 1;
							waterMotion = float4(marked ? Color::PBRMaterialToLinear(inputAlbedo) : Color::IrradianceToLinear(inputAlbedo), 1);
							if (layers >= kIlluminationMaterialLayers) {
								const bool extended = overlay >= kIlluminationExtendedMask && overlay <= kIlluminationExtendedBloodMask + 1;
								specular.w = OpaqueMasks[pixel].x > 0 ? -1 : (marked || extended ? overlay : 0);
								[branch] if (DirectLighting::IsActive()) {
									float3 sunTint;
									const float4 vis = DirectLighting::SampleSurface(pixel, position - eye, position + PrimaryAdjust.xyz, false, sunTint);
									specular.xyz = saturate(sunTint * vis.w);
									lighting = float4(saturate(vis.rgb), -1);
								}
							}
						}
					}
				} else {
					surface.w = RaytracedIllumination::kMismatchedMaterial;
				}
			}
		} else {
			const float3 encoded = NormalGlossTexture[pixel];
			const float3 normal = mul(FrameBuffer::CameraViewInverse[0], float4(GBuffer::DecodeNormal(encoded.xy), 0)).xyz;
			const float3 radiance = needRadiance && opaque ? (Color::SceneGammaToLinear(PreExposure::Decode(MainTexture[pixel])) + PreExposure::Decode(OpaqueSpecular[pixel])) : 0;
			if (opaque && distanceToEye < RaytracedIllumination::kMaxDistance &&
				all(isfinite(radiance)) && all(isfinite(normal)) && dot(normal, normal) > EPSILON_LENGTH_SQ_DEGENERATE) {
				static const float kMaxBounceRadiance = 32.0f;
				outgoing = float4(clamp(radiance, 0, kMaxBounceRadiance), distanceToEye);
				const uint reflectionControls = SharedData::lightLimitFixSettings.ReflectionControls;
				const float3 reflectance = (controls.x & kHitReflection) ? ReflectanceTexture[pixel] : 0;
				const float gloss = any(reflectance > 0) ? RaytracedIllumination::ReflectionGloss(encoded.z, reflectionControls) : 0;
				const float weight = RaytracedIllumination::OpaqueReflectionWeight(reflectance, gloss, reflectionControls);
				// A negative value skips the reflection ray while retaining the roughness guide for diffuse GI.
				surface = float4(normalize(normal), weight > 0 && 1 - gloss <= asfloat(controls.y) ? gloss : -1.0f - gloss);
				if (layers >= kIlluminationRRInputLayers) {
					float4 guide = MotionDepth(position);
					const float2 mv = MotionTexture[pixel];
					motion.xy = all(isfinite(mv)) && all(abs(mv) <= 1) ? mv : guide.xy;
					// The room's depth change would reject the history of a character running along with the camera.
					if (moving)
						guide.w *= RoomShare(motion.xy, guide.xy, extent);
					motion.z = guide.z - f16tof32(f32tof16(guide.z));
					specular = float4(saturate(RaytracedIllumination::PeakChannel(reflectance)), guide.z, 0, guide.w);
				}
				if (water.w == 0)
					water.xy = float2(weight > 0 && 1 - gloss <= asfloat(controls.y) ? weight : 0, moving);
				if (primary > 0 && needRadiance)
					RememberRadiance(position + PrimaryAdjust.xyz, outgoing.rgb, surface.xyz);
			}
		}
	}
	// Preserve the radial residual independently of material validation.
	water.z = outgoing.a - f16tof32(f32tof16(outgoing.a));
	if ((controls.x >> kMaterialViewShift) == kViewPrimaryMatch && surface.w == RaytracedIllumination::kMismatchedMaterial)
		lighting = float4(moving ? float3(1, 0, 0) : float3(1, 0.5f, 0), RaytracedIllumination::kMaterialPreview);
	if (layers >= kIlluminationMaterialLayers)
		Receivers[uint3(id.xy, RaytracedIllumination::kMaterialLighting)] = lighting;
	Receivers[uint3(id.xy, RaytracedIllumination::kRadiance)] = outgoing;
	Receivers[uint3(id.xy, RaytracedIllumination::kSurface)] = surface;
	Receivers[uint3(id.xy, RaytracedIllumination::kWater)] = water;
	if (layers >= kIlluminationRRInputLayers) {
		Receivers[uint3(id.xy, RaytracedIllumination::kSpecularDepthDelta)] = specular;
		Receivers[uint3(id.xy, RaytracedIllumination::kMotion)] = motion;
		Receivers[uint3(id.xy, RaytracedIllumination::kWaterMotionDepth)] = waterMotion;
	}
}
