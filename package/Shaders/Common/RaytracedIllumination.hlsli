#ifndef RAYTRACED_ILLUMINATION_SHARED_HLSLI
#define RAYTRACED_ILLUMINATION_SHARED_HLSLI
#include "Common/NativeReceiverGrid.hlsli"

#ifdef __cplusplus
namespace DX12Native
{
#	define RTI_CONST inline constexpr unsigned
#else
#	include "Common/Math.hlsli"
#	include "Common/IlluminationReceiver.hlsli"
#	include "Common/NativeWaterWaves.hlsli"
#	include "Common/Random.hlsli"
#	define RTI_CONST static const uint
#endif
	RTI_CONST kIlluminationGroup = 8u;
	RTI_CONST kIlluminationCacheSide = 512u;
	RTI_CONST kIlluminationCacheLayers = 4u;
	RTI_CONST kIlluminationInputLayers = 3u;
	RTI_CONST kIlluminationRRInputLayers = 7u;
	RTI_CONST kIlluminationWaterAreas = 8u;
	RTI_CONST kIlluminationRRGI = 1u;
	RTI_CONST kIlluminationRRSpecular = 2u;
	RTI_CONST kIlluminationRRAO = 256u;
	RTI_CONST kIlluminationRRShadow = 4u;
#undef RTI_CONST
#ifdef __cplusplus
}
#else
namespace RaytracedIllumination
{
	static const uint kRadiance = 0u;
	static const uint kSurface = 1u;
	static const uint kWater = 2u;
	static const uint kDiffuseDepth = 3u;
	static const uint kSpecularDepthDelta = 4u;
	static const uint kMotion = 5u;
	static const uint kWaterMotionDepth = 6u;
	static const float kMaxDistance = 60000.0f;
	static const float kCacheCell = 1.0f;
	static const uint kNormalMask = 31u;
	static const uint3 kNormalShift = uint3(16, 21, 26);

	uint PackCacheNormal(float3 normal)
	{
		const uint3 channels = uint3(round(saturate(normal * 0.5f + 0.5f) * kNormalMask)) << kNormalShift;
		return channels.x | channels.y | channels.z;
	}

	float3 CacheNormal(uint bits)
	{
		return float3((bits >> kNormalShift) & kNormalMask) * (2.0f / kNormalMask) - 1;
	}

	static const float kWaterHit = 2.0f;
	static const float kWaterHole = 3.0f;
	static const float kWaterMiss = 4.0f;

	bool SameWaterPlane(float height, float sampleHeight)
	{
		const float halfRelativePrecision = 1.0f / 1024.0f;
		const float minimumPlaneTolerance = 1.0f;
		return abs(height - sampleHeight) <= max(minimumPlaneTolerance, abs(height) * halfRelativePrecision);
	}

	float3 LegacyF0(float3 specular, float gloss)
	{
		const float dielectric = 0.04f;
		const float maximum = 0.95f;
		specular = max(specular, 0.0f) * dielectric;
		const float peak = max(specular.r, max(specular.g, specular.b));
		return specular * (saturate(gloss) * maximum / max(maximum, peak));
	}

	float ReflectionGloss(float authored, float amount)
	{
		const float bias = 2.0f * amount - 1.0f;
		return lerp(authored, bias > 0 ? 1.0f : 0.0f, abs(bias));
	}

	float ReflectionFilter(float roughness)
	{
		const float mirror = 0.15f;
		const float diffuse = 0.55f;
		return smoothstep(mirror, diffuse, roughness);
	}

	float3 WaveNormal(float4 plane)
	{
		return float3(plane.xy, sqrt(saturate(1 - dot(plane.xy, plane.xy))));
	}

	float WaveRoughness(float4 plane)
	{
		if (!any(plane.xy))
			return 0;
		const float3 normal = WaveNormal(plane);
		return NATIVE_WATER_ROUGHNESS(normal.xy / max(normal.z, EPSILON_DIVISION));
	}

	uint CacheKey(float3 world)
	{
		return Random::murmur3(asuint(int3(floor(world / kCacheCell))));
	}

	uint2 CachePixel(uint key)
	{
		return uint2(key, key / kIlluminationCacheSide) & (kIlluminationCacheSide - 1u);
	}
}
#endif
#endif
