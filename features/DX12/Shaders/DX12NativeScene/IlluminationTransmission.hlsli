#ifndef ILLUMINATION_TRANSMISSION_HLSLI
#define ILLUMINATION_TRANSMISSION_HLSLI
#include "Common/IlluminationMaterialFlags.hlsli"
#include "Common/NativeRayVisibility.hlsli"
#include "IlluminationCutout.hlsli"

uint PackedTexel(uint tile, uint2 coord)
{
	const uint2 p = coord & (kHitTextureSide - 1);
	return Atlas.Load(4 * ((tile * kHitTextureSide + p.y) * kHitTextureSide + p.x));
}

float3 Texel(uint tile, uint2 coord)
{
	const uint rgba = PackedTexel(tile, coord);
	const float3 color = float3(rgba & 255, (rgba >> 8) & 255, (rgba >> 16) & 255) / 255.0f;
	return select(color <= 0.04045f, color / 12.92f, pow((color + 0.055f) / 1.055f, 2.4f));
}

float3 SampleTile(uint tile, float2 uv)
{
	const float2 xy = frac(uv) * kHitTextureSide - 0.5f;
	const float2 w = frac(xy);
	const uint2 p = uint2(int2(floor(xy)));
	return lerp(lerp(Texel(tile, p), Texel(tile, p + uint2(1, 0)), w.x),
		lerp(Texel(tile, p + uint2(0, 1)), Texel(tile, p + 1), w.x), w.y);
}

float SampleTileAlpha(uint tile, float2 uv)
{
	const float2 xy = frac(uv) * kHitTextureSide - 0.5f;
	const float2 w = frac(xy);
	const uint2 p = uint2(int2(floor(xy)));
	return lerp(lerp(float(PackedTexel(tile, p) >> 24), float(PackedTexel(tile, p + uint2(1, 0)) >> 24), w.x),
		lerp(float(PackedTexel(tile, p + uint2(0, 1)) >> 24), float(PackedTexel(tile, p + 1) >> 24), w.x), w.y);
}

/** @brief Colour and coverage of a static surface where a ray crosses it. A surface whose texture is loading stays clear. */
float4 SurfaceTexel(HitInstance instance, HitPart part, uint primitive, float2 barycentrics, out float3 average)
{
	average = 1;
	if (part.textureIndex >= StaticTextures)
		return 1;
	const HitTexture material = Textures[part.textureIndex];
	if (material.tile == kHitNoResource)
		return float4(1, 1, 1, 0);
	average = material.average;
	if (!part.hasUV || instance.geometry == kHitNoResource)
		return float4(material.average, 1);
	const uint4 record = Geometry[NonUniformResourceIndex(instance.geometry)].Load4(16 * (instance.offset + primitive));
	const float2 uv = InterpolateUV(record.yzw, barycentrics);
	return float4(SampleTile(material.tile, uv), SampleTileAlpha(material.tile, uv) / 255.0f);
}

/** @brief Hue of a window pane. The authored sunlight already accounts for its transmittance. */
float3 PaneTint(float3 colour)
{
	const float peak = max(colour.r, max(colour.g, colour.b));
	return peak > EPSILON_DIVISION ? colour / peak : 1.0f;
}

float MaskTexel(uint base, uint side, uint2 coord)
{
	const uint2 p = coord & (side - 1);
	const uint address = base + p.y * side + p.x;
	return float((Atlas.Load(address & ~3u) >> (8 * (address & 3u))) & 255) / 255.0f;
}

/** @brief Open share of a window. Volume cells and bounces take one ray, so they read the pane average. */
float PaneOpening(HitInstance instance, HitPart part, uint primitive, float2 barycentrics, bool sharp)
{
	if (part.maskTexture >= StaticTextures)
		return 1;
	const HitTexture mask = Textures[part.maskTexture];
	if (mask.tile == kHitNoResource || !part.hasUV || instance.geometry == kHitNoResource)
		return mask.average.r;
	const uint side = sharp ? kHitMaskSide : kHitMaskCoarseSide;
	const uint base = 4 * mask.tile * kHitTextureSide * kHitTextureSide + (sharp ? 0 : kHitMaskSide * kHitMaskSide);
	const uint4 record = Geometry[NonUniformResourceIndex(instance.geometry)].Load4(16 * (instance.offset + primitive));
	const float2 xy = frac(InterpolateUV(record.yzw, barycentrics)) * side - 0.5f;
	const float2 w = frac(xy);
	const uint2 p = uint2(int2(floor(xy)));
	return lerp(lerp(MaskTexel(base, side, p), MaskTexel(base, side, p + uint2(1, 0)), w.x),
		lerp(MaskTexel(base, side, p + uint2(0, 1)), MaskTexel(base, side, p + 1), w.x), w.y);
}

float3 BlendTransmittance(HitInstance instance, HitPart part, uint primitive, float2 barycentrics, bool sharp)
{
	float3 average;
	const float4 texel = SurfaceTexel(instance, part, primitive, barycentrics, average);
	if (part.flags & kIlluminationWindow)
		return PaneTint(texel.rgb) * PaneOpening(instance, part, primitive, barycentrics, sharp);
	const float coverage = saturate(texel.a * float(part.alphaCutoff) / kIlluminationOpacityScale);
	// Diffuse color represents two crossings of the pane, so one crossing takes the root.
	const float3 filter = (part.flags & kIlluminationGlass) ? sqrt(saturate(texel.rgb * part.tint)) : 0.0f;
	return lerp(1.0f, filter, coverage);
}

static const float kOpaqueTransmittance = 0.01f;

/** @brief Tint of the blended surfaces between two points that no solid surface separates. */
float3 GlassTransmittance(RaytracingAccelerationStructure scene, RayDesc ray, bool sharp)
{
	float3 transmittance = 1;
	if (ray.TMax <= ray.TMin)
		return transmittance;
	uint2 last = kHitNoResource;
	RayQuery<RAY_FLAG_FORCE_NON_OPAQUE> query;
	query.TraceRayInline(scene, RAY_FLAG_NONE, kTranslucentCaster, ray);
	while (query.Proceed()) {
		const uint2 key = uint2(query.CandidateInstanceIndex(), query.CandidatePrimitiveIndex());
		if (query.CandidateInstanceID() >= StaticCount || all(key == last))
			continue;
		last = key;
		const HitInstance instance = StaticDirectory.Load<HitInstance>(query.CandidateInstanceID() * sizeof(HitInstance));
		const HitPart part = FindPart(StaticDirectory, instance, StaticCount, key.y);
		if (!(part.flags & kIlluminationTranslucent))
			continue;
		transmittance *= BlendTransmittance(instance, part, key.y, query.CandidateTriangleBarycentrics(), sharp);
		if (all(transmittance < kOpaqueTransmittance))
			return 0;
	}
	return transmittance;
}

/** @brief Finds a moving object on a ray, testing its cutouts. */
bool MovingOccluded(RaytracingAccelerationStructure scene, RayDesc ray)
{
#if defined(RTI_PIPELINE)
	return IntersectsNativeScene(scene, ray, true);
#else
	RayQuery<RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH> query;
	query.TraceRayInline(scene, RAY_FLAG_NONE, kDynamicCaster, ray);
	while (query.Proceed()) {
		if (AcceptCutout(true, query.CandidateInstanceIndex(), query.CandidatePrimitiveIndex(), query.CandidateTriangleBarycentrics()))
			query.CommitNonOpaqueTriangleHit();
	}
	return query.CommittedStatus() == COMMITTED_TRIANGLE_HIT;
#endif
}

static const float kCarriedLampClearance = 16.0f;

// A lamp may sit slightly inside any mesh, so nothing this close blocks it.
static const float kLampCore = 8.0f;

/** @brief Distance from a lamp within which its own fixture does not block it. */
float FixtureClearance(float packed)
{
	return packed >= kDirectCarriedLamp ? packed - kDirectCarriedLamp : packed;
}

bool IsOwnFixture(HitInstance instance, uint reference)
{
	return instance.lampFixture || (reference && instance.reference == reference);
}

/** @brief Finds static geometry on a ray that is not part of the lamp's own fixture. */
bool SurroundingsOccluded(RaytracingAccelerationStructure scene, RayDesc ray, uint reference)
{
	RayQuery<RAY_FLAG_FORCE_NON_OPAQUE> query;
	query.TraceRayInline(scene, RAY_FLAG_NONE, kStaticCasters, ray);
	while (query.Proceed()) {
		const uint index = query.CandidateInstanceID();
		if (index >= StaticCount)
			return true;
		if (!IsOwnFixture(StaticDirectory.Load<HitInstance>(index * sizeof(HitInstance)), reference))
			return true;
	}
	return false;
}

/** @brief Lamp light that arrives along a ray. Only the lamp's own fixture is ignored within the clearance. */
float3 LampRayTransmittance(RaytracingAccelerationStructure scene, RaytracingAccelerationStructure movingScene, bool hasMoving,
	RayDesc ray, float packedClearance, uint reference, float4 movingMin, float4 movingMax, bool coloured)
{
	const float reach = ray.TMax;
	const float clearance = FixtureClearance(packedClearance);
	ray.TMax = reach - clearance;
	if (ray.TMax > ray.TMin && IntersectsNativeScene(scene, ray))
		return 0;
	const RayDesc glass = ray;
	[branch] if (StaticCount && reference != kHitAnyFixture && clearance > kLampCore) {
		RayDesc near = ray;
		near.TMin = max(ray.TMin, ray.TMax);
		near.TMax = reach - kLampCore;
		if (near.TMax > near.TMin && SurroundingsOccluded(scene, near, reference))
			return 0;
	}
	// A carried torch sits inside its own mesh and the hand.
	ray.TMax = reach - (packedClearance >= kDirectCarriedLamp ? min(clearance, kCarriedLampClearance) : 0.0f);
	if (hasMoving && ray.TMax > ray.TMin && NativeRayMayIntersectBounds(ray, movingMin, movingMax) && MovingOccluded(movingScene, ray))
		return 0;
	return coloured ? GlassTransmittance(scene, glass, true) : 1.0f;
}

/** @brief Sunlight that arrives through Interior Sun windows, tinted by glass. Gaps in the walls admit it only if no window is needed. */
float3 SunTransmittance(RaytracingAccelerationStructure scene, RaytracingAccelerationStructure movingScene, bool hasMoving,
	float3 receiver, float3 direction, float4 movingMin, float4 movingMax, bool coloured, bool sharp, bool needsWindow)
{
	RayDesc ray;
	ray.Origin = receiver + direction * kNativeRayMinDistance;
	ray.Direction = direction;
	ray.TMin = kNativeRayMinDistance;
	ray.TMax = kNativeRayMaxDistance;
	float3 pane = 1;
	float nearest = kNativeRayMaxDistance, opening = 1;
	RayQuery<RAY_FLAG_FORCE_NON_OPAQUE> query;
	query.TraceRayInline(scene, RAY_FLAG_NONE, kStaticCasters, ray);
	while (query.Proceed()) {
		const uint index = query.CandidateInstanceID(), primitive = query.CandidatePrimitiveIndex();
		if (index >= StaticCount)
			return 0;
		const HitInstance instance = StaticDirectory.Load<HitInstance>(index * sizeof(HitInstance));
		const HitPart part = FindPart(StaticDirectory, instance, StaticCount, primitive);
		if (!instance.partCount || !(part.flags & kIlluminationWindow))
			return 0;
		// Sheets of one window repeat the bars slightly apart, so only the nearest one draws them.
		[branch] if (query.CandidateTriangleRayT() < nearest) {
			nearest = query.CandidateTriangleRayT();
			opening = PaneOpening(instance, part, primitive, query.CandidateTriangleBarycentrics(), sharp);
		}
		[branch] if (coloured) {
			// Panes often have two sheets, so the darkest one counts instead of the product.
			float3 average;
			const float3 colour = SurfaceTexel(instance, part, primitive, query.CandidateTriangleBarycentrics(), average).rgb;
			pane = min(pane, PaneTint(colour));
		}
	}
	if (opening <= 0 || (needsWindow && nearest == kNativeRayMaxDistance) || (hasMoving && NativeRayMayIntersectBounds(ray, movingMin, movingMax) && MovingOccluded(movingScene, ray)))
		return 0;
	[branch] if (coloured)
		pane *= GlassTransmittance(scene, ray, sharp);
	return pane * opening;
}
#endif
