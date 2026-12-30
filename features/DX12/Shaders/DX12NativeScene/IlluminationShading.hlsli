#ifndef ILLUMINATION_SHADING_HLSLI
#define ILLUMINATION_SHADING_HLSLI
#include "Common/DirectLightingABI.hlsli"
#include "Common/IlluminationHit.hlsli"
#include "Common/IlluminationMaterialFlags.hlsli"
#include "Common/IlluminationSampling.hlsli"
#include "Common/IlluminationBins.hlsli"
#include "Common/Random.hlsli"
#include "NativeIce.hlsli"
#include "NativeLightFalloff.hlsli"

ByteAddressBuffer Atlas : register(t4);
ByteAddressBuffer StaticDirectory : register(t5);
ByteAddressBuffer MovingDirectory : register(t6);
StructuredBuffer<HitTexture> Textures : register(t7);
StructuredBuffer<HitLight> Lights : register(t8);
Texture2D<uint> Clusters : register(t9);
#include "IlluminationTransmission.hlsli"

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

/** @brief Limits a radiance by its strongest channel, which keeps its hue. */
float3 LimitRadiance(float3 radiance, float limit)
{
	const float peak = max(radiance.r, max(radiance.g, radiance.b));
	return max(radiance, 0) * (peak > limit ? limit / peak : 1.0f);
}

bool Visible(float3 world, float3 direction, float distance)
{
	return !NativeEmitterOccludedBounded(Scene, MovingScene, (Flags & kHitMoving) != 0, world, direction, distance, 0, MovingMin, MovingMax);
}

uint GlassScenes()
{
	return (Flags & kHitTranslucent) ? kDirectStaticGlass | kDirectMovingGlass : 0;
}

float3 SunArrival(float3 world, float3 direction)
{
	if (SunMode == kSecondarySunOff)
		return 1;
	CountTrace(kShadowQueries, 1);
	if (!(Flags & kHitTracedLamps))
		return Visible(world, direction, kNativeRayMaxDistance);
	// Outdoor bounces use the same cutout and glass rules as the primary directional light.
	if (SunMode == kSecondarySunExterior)
		return LampRayTransmittance(Scene, MovingScene, (Flags & kHitMoving) != 0, SunRay(world, direction), 0, 0, MovingMin, MovingMax, GlassScenes());
	bool moverBlocks;
	const float3 sun = SunTransmittance(Scene, MovingScene, (Flags & kHitMoving) != 0, world, direction, MovingMin, MovingMax, (Flags & kHitTranslucent) != 0, GlassScenes(), false, (Flags & kHitWindowSun) != 0, moverBlocks);
	return moverBlocks ? 0.0f : sun;
}

float3 LampArrival(float3 world, float3 direction, float distance, float clearance, uint reference)
{
	if (!(Flags & kHitShadows) || clearance < 0)
		return 1;
	CountTrace(kShadowQueries, 1);
	if (!(Flags & kHitTracedLamps))
		return Visible(world, direction, distance);
	RayDesc ray;
	ray.Origin = world + direction * kNativeRayMinDistance;
	ray.Direction = direction;
	ray.TMin = kNativeRayMinDistance;
	ray.TMax = min(distance, kNativeRayMaxDistance) - kNativeRayMinDistance;
	return LampRayTransmittance(Scene, MovingScene, (Flags & kHitMoving) != 0, ray, clearance, reference, MovingMin, MovingMax, GlassScenes());
}

float3 Irradiance(float3 world, float3 n, float lampChoice)
{
	float3 value = AmbientCube(n);
	const float3 sun = LightingVector(kHitAmbientAxes);
	const float3 directional = LightingVector(kHitAmbientAxes + 1);
	const float cosine = saturate(dot(n, sun));
	[branch] if (cosine > 0 && any(directional > 0))
		value += cosine * directional * SunArrival(world, sun);

	uint cluster = 0;
	const bool clustered = (Flags & kHitClusters) != 0;
	const bool coarse = (Flags & kHitCoarseGrid) != 0;
	const bool patched = clustered && coarse;
	uint extra = 0;
	LampBins bins = (LampBins)0;
	uint count = LightCount;
	if (coarse && !patched) {
		bins = FindLampBins(world);
		count = min(bins.count, kClusterLightLimit);
	} else if (clustered) {
		count = NativeClusterWorldIndex(Clusters, world, cluster) ?
			min(Clusters[NativeClusterTexel(NativeClusterOffset(cluster))], kClusterLightLimit) : 0;
		[branch] if (patched)
			extra = ExtraLampCount();
		count += extra;
	}
	CountTrace(kLightCandidates, count);
	const bool sampled = (Flags & kHitTracedLamps) != 0;
	float3 chosen = 0, chosenDirection = 0;
	float chosenScore = 0, chosenDistance = 0, chosenClearance = 0, total = 0;
	uint chosenReference = 0;
	[loop] for (uint i = 0; i < count; ++i)
	{
		uint index = i;
		[branch] if (i < extra)
			index = ExtraLamp(i);
		else if (coarse && !patched)
			index = NextLamp(bins);
		else if (clustered) {
			index = NativeClusterLightIndex(Clusters, cluster, i - extra);
			[branch] if (patched && index < LightCount)
				if (ReplacedLamp(index)) continue;
		}
		if (index >= LightCount)
			continue;
		const HitLight light = Lights[index];
		if (light.colorClearance.w <= kDirectUntraceable)
			continue;
		const float3 delta = light.positionRadius.xyz - world;
		const float d2 = dot(delta, delta);
		if (d2 <= EPSILON_LENGTH_SQ_DEGENERATE || d2 >= light.positionRadius.w * light.positionRadius.w)
			continue;
		const float distance = sqrt(d2);
		const float3 l = delta / distance;
		const float falloff = NativeLightFalloff(light.positionRadius, light.spot, light.attenuation, d2, distance, l);
		const float3 contribution = light.colorClearance.rgb * falloff * saturate(dot(n, l));
		const float score = max(contribution.r, max(contribution.g, contribution.b));
		total += score;
		if (score > 0 && (sampled ? IlluminationSampling::WeightedDraw(score, total, lampChoice) : score > chosenScore)) {
			chosen = contribution;
			chosenScore = score;
			chosenDirection = l;
			chosenDistance = distance;
			chosenClearance = light.colorClearance.w;
			chosenReference = light.reference;
		}
	}
	// A sampled lamp stands for all of them, so its light is divided by the chance of picking it.
	[branch] if (chosenScore > 0)
		value += chosen * (sampled ? total / chosenScore : 1.0f) * LampArrival(world, chosenDirection, chosenDistance, chosenClearance, chosenReference);
	return value;
}

/** @brief Reports a surface whose glow already reaches the scene as a lamp. */
bool GlowsAsLamp(BounceHit hit)
{
	if (!(Flags & kHitGlowLamps) || hit.instance >= (hit.moving ? MovingCount : StaticCount))
		return false;
	const uint address = hit.instance * sizeof(HitInstance);
	if (hit.moving) {
		const HitInstance mover = MovingDirectory.Load<HitInstance>(address);
		return (FindPart(MovingDirectory, mover, MovingCount, hit.primitive).flags & kIlluminationGlowing) != 0;
	}
	const HitInstance instance = StaticDirectory.Load<HitInstance>(address);
	return (FindPart(StaticDirectory, instance, StaticCount, hit.primitive).flags & kIlluminationGlowing) != 0;
}

float4 ShadeHit(BounceHit hit, float3 world, float3 incident, bool reflection, float lampChoice)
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
			[unroll] for (uint i = 0; i < 3; ++i)
			{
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
		[branch] if (reflection && hasNormal && part.hasUV && material.tile != kHitNoResource)
		{
			albedo = SampleTile(material.tile, InterpolateUV(packedUV, hit.barycentrics));
		}
	}
	albedo *= part.tint;
	float3 emission = part.emission;
	[branch] if (any(emission > 0))
	{
		if (part.glowTexture != kHitNoResource) {
			const HitTexture glow = Textures[part.glowTexture + (hit.moving ? StaticTextures : 0)];
			emission *= reflection && hasNormal && part.hasUV && glow.tile != kHitNoResource ?
			                SampleTile(glow.tile, InterpolateUV(packedUV, hit.barycentrics)) :
			                glow.average;
		}
		if (!(part.flags & kIlluminationSelfLit))
			emission *= saturate(albedo);
		if (!reflection && (Flags & kHitGlowLamps) && (part.flags & kIlluminationGlowing))
			emission = 0;
	}
	static const float kMaxRadiance = 32.0f;
	// A resident BLAS can outlive its triangle shading page. Keep the hit instead of reflecting sky through it.
	[branch] if (!hasNormal)
	{
		float3 ambient = 0;
		[unroll] for (uint axis = 0; axis < kHitAmbientAxes; ++axis)
			ambient += LightingVector(axis);
		const float3 fallback = emission + saturate(albedo) * (ambient / kHitAmbientAxes);
		return all(isfinite(fallback)) ? float4(LimitRadiance(fallback, kMaxRadiance), 1) : 0;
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
	const float3 value = emission + saturate(albedo) * Irradiance(world + normal * kNativeRayMinDistance, normal, lampChoice);
	return all(isfinite(value)) ? float4(LimitRadiance(value, kMaxRadiance), 1) : 0;
}
#endif
