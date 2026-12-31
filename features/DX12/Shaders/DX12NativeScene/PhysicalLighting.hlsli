#ifndef RTI_PHYSICAL_LIGHTING
#define RTI_PHYSICAL_LIGHTING
#include "PhysicalSurface.hlsli"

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

struct PhysicalLamps
{
	LampBins bins;
	uint count, cluster, extra;
	bool clustered, coarse, patched;
};

PhysicalLamps GatherSurfaceLights(float3 world)
{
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
	PhysicalLamps result = { bins, count, cluster, extra, clustered, coarse, patched };
	return result;
}

uint SurfaceLightIndex(inout PhysicalLamps lamps, uint i)
{
	if (i < lamps.extra)
		return ExtraLamp(i);
	if (lamps.coarse && !lamps.patched)
		return NextLamp(lamps.bins);
	if (!lamps.clustered)
		return i;
	const uint index = NativePackedLightIndex(Clusters, lamps.cluster, i - lamps.extra);
	[branch] if (lamps.patched && index < LightCount)
		if (ReplacedLamp(index))
			return kHitNoResource;
	return index;
}

float LampAngle(HitLight light, float distance)
{
	const float radius = light.attenuation.z > 0 ? light.attenuation.w : light.attenuation.y;
	return (Flags & kHitTracedLamps) ? saturate(radius / max(distance, EPSILON_DIVISION)) : 0;
}

float3 MaterialAmbient(PhysicalSurface m, SurfaceEnergy e, float3 view, float specular)
{
	float3 value = e.ambient * AmbientCube(m.normal);
	if (any(e.backAmbient > 0))
		value += e.backAmbient * AmbientCube(-m.normal);
	if (specular > 0)
		value += specular * e.reflected * AmbientCube(reflect(-view, m.normal));
	return value;
}

float3 PrimaryLighting(SurfaceFrame f, PhysicalSurface m, SurfaceEnergy e, float3 lampVisibility, float3 sunVisibility)
{
	const float micro = asfloat(RadianceCache[uint3(2, kIlluminationCacheSide, 3)]);
	const float3 sun = LightingVector(kHitAmbientAxes);
	const float3 directional = LightingVector(kHitAmbientAxes + 1);
	float3 value = 0;
	if (any(directional > 0) && any(sunVisibility > 0))
		value += PhysicalDirect(m, e, f, sun, 0, micro, true) * directional * sunVisibility;
	[branch] if (!any(lampVisibility > 0) || !LightCount)
		return value;
	PhysicalLamps lamps = GatherSurfaceLights(f.world);
	float3 direct = 0;
	[loop] for (uint i = 0; i < lamps.count; ++i) {
		const uint index = SurfaceLightIndex(lamps, i);
		if (index >= LightCount)
			continue;
		const HitLight light = Lights[index];
		const float3 delta = light.positionRadius.xyz - f.world;
		const float d2 = dot(delta, delta);
		if (d2 <= EPSILON_LENGTH_SQ_DEGENERATE || d2 >= light.positionRadius.w * light.positionRadius.w)
			continue;
		const float distance = sqrt(d2);
		const float3 l = delta / distance;
		const float falloff = NativeLightFalloff(light.positionRadius, light.spot, light.attenuation, d2, distance, l);
		if (falloff > 0)
			direct += light.colorClearance.rgb * falloff * PhysicalDirect(m, e, f, l, LampAngle(light, distance), micro, true);
	}
	return value + direct * lampVisibility;
}
#endif
