#ifndef ILLUMINATION_SHADING_HLSLI
#define ILLUMINATION_SHADING_HLSLI
#include "Common/IlluminationHit.hlsli"
#include "Common/IlluminationMaterialFlags.hlsli"
#include "Common/NativeClusterLayout.hlsli"
#include "NativeIce.hlsli"
#include "NativeLightFalloff.hlsli"

ByteAddressBuffer Atlas : register(t4);
ByteAddressBuffer StaticDirectory : register(t5);
ByteAddressBuffer MovingDirectory : register(t6);
StructuredBuffer<HitTexture> Textures : register(t7);
StructuredBuffer<HitLight> Lights : register(t8);
Texture2D<uint> Clusters : register(t9);
ByteAddressBuffer Geometry[kHitGeometrySlots] : register(t0, space1);

struct BounceHit
{
	float distance;
	uint instance, primitive;
	float2 barycentrics;
	float3x3 worldToObject;
	bool moving;
};

float3 LightingVector(uint column)
{
	const uint2 p = uint2(column, kIlluminationCacheSide);
	return asfloat(uint3(RadianceCache[uint3(p, 0)], RadianceCache[uint3(p, 1)], RadianceCache[uint3(p, 2)]));
}

float3 AmbientCube(float3 n)
{
	const float3 weight = n * n;
	return weight.x * LightingVector(n.x < 0 ? 1 : 0) +
	       weight.y * LightingVector(n.y < 0 ? 3 : 2) +
	       weight.z * LightingVector(n.z < 0 ? 5 : 4);
}

bool Visible(float3 world, float3 direction, float distance)
{
	return !(Flags & kHitShadows) || !NativeEmitterOccludedBounded(Scene, MovingScene, HasMoving != 0, world,
		direction, distance, 0, MovingMin, MovingMax);
}

float3 Irradiance(float3 world, float3 n)
{
	float3 value = AmbientCube(n);
	const float3 sun = LightingVector(kHitAmbientAxes);
	const float3 directional = LightingVector(kHitAmbientAxes + 1);
	const float cosine = saturate(dot(n, sun));
	[branch] if (cosine > 0 && any(directional > 0) && Visible(world, sun, kNativeRayMaxDistance))
		value += cosine * directional;

	uint cluster = 0;
	const bool clustered = (Flags & kHitClusters) != 0;
	uint count = min(LightCount, kClusterDirectIndices);
	if (clustered) {
		if (!NativeClusterWorldIndex(Clusters, world, cluster))
			return value;
		count = min(Clusters[NativeClusterTexel(NativeClusterOffset(cluster))], kClusterDirectIndices);
	}
	float3 best = 0, bestDirection = 0;
	float bestScore = 0, bestDistance = 0;
	[loop] for (uint i = 0; i < count; ++i) {
		const uint index = clustered ? NativeClusterLightIndex(Clusters, cluster, i) : i;
		if (index >= LightCount)
			continue;
		const HitLight light = Lights[index];
		const float3 delta = light.positionRadius.xyz - world;
		const float d2 = dot(delta, delta);
		if (d2 <= EPSILON_LENGTH_SQ_DEGENERATE || d2 >= light.positionRadius.w * light.positionRadius.w)
			continue;
		const float distance = sqrt(d2);
		const float3 l = delta / distance;
		const float falloff = NativeLightFalloff(light.positionRadius, light.spot, light.attenuation, d2, distance, l);
		const float3 contribution = light.colorFade.rgb * light.colorFade.w * falloff * saturate(dot(n, l));
		const float score = max(contribution.r, max(contribution.g, contribution.b));
		if (score > bestScore) {
			best = contribution;
			bestScore = score;
			bestDirection = l;
			bestDistance = distance;
		}
	}
	[branch] if (bestScore > 0 && Visible(world, bestDirection, bestDistance))
		value += best;
	return value;
}

float2 UnpackUV(uint bits)
{
	return float2(f16tof32(bits), f16tof32(bits >> 16));
}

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

HitPart FindPart(ByteAddressBuffer directory, HitInstance instance, uint count, uint primitive)
{
	HitPart part = (HitPart)0;
	part.tint = 1;
	part.textureIndex = kHitNoResource;
	uint lo = instance.firstPart;
	uint hi = lo + instance.partCount;
	[loop] while (lo < hi) {
		const uint mid = lo + (hi - lo) / 2;
		const HitPart candidate = directory.Load<HitPart>(count * sizeof(HitInstance) + mid * sizeof(HitPart));
		if (candidate.firstTriangle <= primitive) {
			part = candidate;
			lo = mid + 1;
		} else {
			hi = mid;
		}
	}
	return part;
}

float2 InterpolateUV(uint3 packedUV, float2 b)
{
	return (1 - b.x - b.y) * UnpackUV(packedUV.x) + b.x * UnpackUV(packedUV.y) + b.y * UnpackUV(packedUV.z);
}

bool AcceptFoliage(uint index, uint primitive, float2 barycentrics)
{
	if (index >= StaticCount)
		return false;
	const HitInstance instance = StaticDirectory.Load<HitInstance>(index * sizeof(HitInstance));
	if (instance.geometry == kHitNoResource)
		return false;
	const HitPart part = FindPart(StaticDirectory, instance, StaticCount, primitive);
	if (!part.alphaCutoff)
		return true;
	if (!part.hasUV || part.textureIndex >= StaticTextures)
		return false;
	const uint tile = Textures[part.textureIndex].tile;
	if (tile == kHitNoResource)
		return false;
	const uint4 record = Geometry[NonUniformResourceIndex(instance.geometry)].Load4(16 * (instance.offset + primitive));
	const float2 xy = frac(InterpolateUV(record.yzw, barycentrics)) * kHitTextureSide - 0.5f;
	const float2 w = frac(xy);
	const uint2 p = uint2(int2(floor(xy)));
	const float alpha = lerp(lerp(float(PackedTexel(tile, p) >> 24), float(PackedTexel(tile, p + uint2(1, 0)) >> 24), w.x),
		lerp(float(PackedTexel(tile, p + uint2(0, 1)) >> 24), float(PackedTexel(tile, p + 1) >> 24), w.x), w.y);
	return alpha >= part.alphaCutoff;
}

float4 ShadeHit(BounceHit hit, float3 world, float3 incident, bool reflection)
{
	if (hit.instance >= (hit.moving ? MovingCount : StaticCount))
		return 0;
	const uint address = hit.instance * sizeof(HitInstance);
	HitInstance instance;
	HitPart part;
	float3 normal = 0;
	uint3 packedUV = 0;
	if (hit.moving) {
		instance = MovingDirectory.Load<HitInstance>(address);
		part = FindPart(MovingDirectory, instance, MovingCount, hit.primitive);
		if (instance.geometry != kHitNoResource) {
			const uint3 indices = Geometry[NonUniformResourceIndex(instance.geometry + 1)].Load3(12 * hit.primitive);
			float3 p[3];
			[unroll] for (uint i = 0; i < 3; ++i) {
				p[i] = asfloat(Geometry[NonUniformResourceIndex(instance.geometry)].Load3(12 * indices[i]));
				if (reflection && instance.offset != kHitNoResource)
					packedUV[i] = MovingDirectory.Load(instance.offset + 4 * indices[i]);
			}
			normal = cross(p[1] - p[0], p[2] - p[0]);
		}
		if (instance.offset == kHitNoResource)
			part.hasUV = 0;
	} else {
		instance = StaticDirectory.Load<HitInstance>(address);
		part = FindPart(StaticDirectory, instance, StaticCount, hit.primitive);
		if (instance.geometry != kHitNoResource) {
			const uint4 record = Geometry[NonUniformResourceIndex(instance.geometry)].Load4(16 * (instance.offset + hit.primitive));
			normal = float3((record.x >> uint3(0, 10, 20)) & 1023) * (2.0f / 1023.0f) - 1;
			packedUV = record.yzw;
		}
	}
	normal = mul(normal, hit.worldToObject);
	const bool hasNormal = dot(normal, normal) > EPSILON_LENGTH_SQ_DEGENERATE && all(isfinite(normal));
	if (!hasNormal && !reflection)
		return 0;

	static const float kNeutral = 0.18f;
	float3 albedo = kNeutral;
	if (part.textureIndex != kHitNoResource) {
		const HitTexture material = Textures[part.textureIndex + (hit.moving ? StaticTextures : 0)];
		albedo = material.average;
		[branch] if (reflection && hasNormal && part.hasUV && material.tile != kHitNoResource) {
			albedo = SampleTile(material.tile, InterpolateUV(packedUV, hit.barycentrics));
		}
	}
	albedo *= part.tint;
	static const float kMaxRadiance = 32.0f;
	// A resident BLAS can outlive its triangle shading page. Keep the hit instead of reflecting sky through it.
	[branch] if (!hasNormal) {
		float3 ambient = 0;
		[unroll] for (uint axis = 0; axis < kHitAmbientAxes; ++axis)
			ambient += LightingVector(axis);
		const float3 fallback = part.emission + saturate(albedo) * (ambient / kHitAmbientAxes);
		return all(isfinite(fallback)) ? float4(clamp(fallback, 0, kMaxRadiance), 1) : 0;
	}
	normal = normalize(normal);
	if (dot(normal, incident) > 0)
		normal = -normal;
	if (part.flags & kIlluminationIce) {
		float noise;
		const float3 ice = NativeIceReflectance(normal, world, hit.distance, 1, noise);
		albedo = lerp(albedo, ice, kIceTintStrength);
	}
	if (part.flags & (kIlluminationSnow | kIlluminationProjectedSnow)) {
		const float coverage = (part.flags & kIlluminationSnow) ? 1.0f : saturate(normal.z);
		NativeSnowSurface snow;
		const float footprint = hit.distance / max(Size.y, 1u);
		if (coverage > 0 && NativeEvaluateSnowSurface(coverage, world, normal, footprint, false, snow)) {
			albedo = lerp(albedo, snow.diffuseReflectance, coverage);
			normal = normalize(lerp(normal, snow.normal, coverage));
		}
	}
	const float3 value = part.emission + saturate(albedo) * Irradiance(world + normal * kNativeRayMinDistance, normal);
	return all(isfinite(value)) ? float4(clamp(value, 0, kMaxRadiance), 1) : 0;
}
#endif
