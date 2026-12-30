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
#define RTI_SURFACE_MATERIALS 1
#include "IlluminationTransmission.hlsli"

struct BounceHit
{
	float distance;
	uint instance, primitive;
	float2 barycentrics;
	float3x3 worldToObject;
	bool moving;
};

#include "PhysicalLighting.hlsli"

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

float3 VisibilityOrigin(float3 front, SurfaceFrame f, bool sheet, float3 direction)
{
	return sheet && dot(f.n, direction) < 0 ? f.world - f.n * kNativeRayMinDistance : front;
}

float3 ShadeBounceLights(float3 world, float3 n, float lampChoice, SurfaceFrame f, PhysicalSurface m, bool physical, bool reflection)
{
	const SurfaceEnergy energy = ResolveEnergy(m, f.v);
	const bool sheet = physical && ThinSheet(m);
	float3 value = physical ? MaterialAmbient(m, energy, f.v, reflection ? 1 : 0) : m.base * AmbientCube(n);
	const float3 sun = LightingVector(kHitAmbientAxes);
	const float3 directional = LightingVector(kHitAmbientAxes + 1);
	const float3 sunResponse = physical ? PhysicalDirect(m, energy, f, sun, 0, 1, reflection) : m.base * saturate(dot(n, sun));
	[branch] if (any(sunResponse > 0) && any(directional > 0))
		value += sunResponse * directional * SunArrival(VisibilityOrigin(world, f, sheet, sun), sun);

	PhysicalLamps lamps = GatherSurfaceLights(world);
	const uint count = lamps.count;
	CountTrace(kLightCandidates, count);
	const bool sampled = (Flags & kHitTracedLamps) != 0;
	float3 chosen = 0, chosenDirection = 0;
	float chosenScore = 0, chosenDistance = 0, chosenClearance = 0, total = 0;
	uint chosenReference = 0;
	[loop] for (uint i = 0; i < count; ++i)
	{
		const uint index = SurfaceLightIndex(lamps, i);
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
		const float3 response = physical ? PhysicalDirect(m, energy, f, l, LampAngle(light, distance), 1, reflection) : m.base * saturate(dot(n, l));
		const float3 contribution = light.colorClearance.rgb * falloff * response;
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
		value += chosen * (sampled ? total / chosenScore : 1.0f) *
			LampArrival(VisibilityOrigin(world, f, sheet, chosenDirection), chosenDirection, chosenDistance, chosenClearance, chosenReference);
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
				if (instance.offset != kHitNoResource)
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

	SurfaceFrame f = (SurfaceFrame)0;
	f.world = world;
	f.distanceToEye = hit.distance;
	f.moving = hit.moving;
	f.mapped = hasNormal && part.hasUV;
	f.uv = f.mapped ? InterpolateUV(packedUV, hit.barycentrics) : 0;
	f.v = -incident;
	f.n = SafeDirection(normal, f.v);
	if (dot(f.n, incident) > 0)
		f.n = -f.n;
	const float kReflectionFootprint = 0.125f;
	const float kDiffuseMeanDistance = 4096;
	f.footprint = reflection ? kReflectionFootprint : lerp(kHitSecondaryFootprint, 1, saturate(hit.distance / kDiffuseMeanDistance));
	f.span = max(rcp(float(kHitTextureSide)), f.footprint) / kHitTextureSide;
	PhysicalSurface m = (PhysicalSurface)0;
	bool physical = false;
	[branch] if ((instance.materialKey & kHitHasResponse) && f.mapped) {
		const float4 tangent = LocalTangent(hit.moving, instance, hit.primitive);
		const float3 t = mul(tangent.xyz, hit.worldToObject);
		f.t = SafeDirection(t - dot(t, f.n) * f.n, 0);
		f.b = cross(f.n, f.t) * tangent.w;
		physical = ReadPhysicalSurface(f, instance, part, hit.primitive, hit.barycentrics, m);
	}
	if (!physical) {
		const SurfaceResponse evaluated = EvaluateSurface(part, hit.moving, f.mapped, f.uv, f.footprint, !reflection);
		m.base = saturate(evaluated.albedo);
		m.emission = evaluated.emission;
		m.normal = f.n;
		m.rmaos = float4(1, 0, 1, kNeutralF0);
	}
	if (!reflection && (Flags & kHitGlowLamps) && (part.flags & kIlluminationGlowing))
		m.emission = 0;
	[branch] if (!hasNormal) {
		float3 ambient = 0;
		[unroll] for (uint axis = 0; axis < kHitAmbientAxes; ++axis)
			ambient += LightingVector(axis);
		const float3 fallback = m.emission + m.base * (ambient / kHitAmbientAxes);
		return all(isfinite(fallback)) ? float4(LimitRadiance(fallback, kMaxHitRadiance), 1) : 0;
	}
	ApplyClimate(f, part.flags, m);
	const float3 value = m.emission + ShadeBounceLights(world + f.n * kNativeRayMinDistance, m.normal, lampChoice, f, m, physical, reflection);
	return all(isfinite(value)) ? float4(LimitRadiance(value, kMaxHitRadiance), 1) : 0;
}
#endif
