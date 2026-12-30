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
	RTI_CONST kIlluminationRRInputLayers = 6u;
	RTI_CONST kIlluminationWaterAreas = 8u;
RTI_CONST kWaterTileAxis = 8u;
RTI_CONST kWaterTileCount = kWaterTileAxis * kWaterTileAxis;
#undef RTI_CONST
#ifdef __cplusplus
}
#else
namespace RaytracedIllumination
{
	static const uint kRadiance = 0u;
	static const uint kSurface = 1u;
	static const uint kWater = 2u;
	static const uint kSpecularDepthDelta = 3u;
	static const uint kMotion = 4u;
	static const uint kWaterMotionDepth = 5u;
// Dry pixels reuse the water guide for diffuse RGB and reflected blue. Motion.w and
// SpecularDepthDelta.z hold reflected red and green. Water.y retains the mover sign.
static const float kResolvedOpaque = 2.0f;

bool HasOpaqueResponse(float4 plane)
{
	return plane.w == 0 && abs(plane.y) == kResolvedOpaque;
}
	// Without reconstruction there are no extra guide layers. Store two 13-bit
	// words in finite FP16 values >= 4, preserving the moving sign and depth residual.
	static const uint kResponseBase = 0x4400u;
	static const float kCompactResponse = 4.0f;

	float2 PackResponse(float3 reflected, float diffuse, bool moving)
	{
		const uint3 rgb = uint3(round(sqrt(saturate(reflected)) * float3(63, 127, 63)));
		const uint share = uint(round(saturate(diffuse) * 127));
		const uint2 words = uint2(rgb.r | (rgb.g << 6), rgb.b | (share << 6));
		return f16tof32(words + kResponseBase) * float2(1, moving ? 1 : -1);
	}

	float4 UnpackResponse(float2 packed)
	{
		const uint2 words = f32tof16(abs(packed)) - kResponseBase;
		const float3 rgb = float3(words.x & 63, words.x >> 6, words.y & 63) / float3(63, 127, 63);
		return float4(rgb * rgb, (words.y >> 6) / 127.0f);
	}

	static const float kMaxDistance = 60000.0f;
	static const float kCacheCell = 1.0f;
	static const uint kNormalMask = 31u;
	static const uint kStableRadiance = 1u << 31u;
	static const float kMismatchedMaterial = -3.0f;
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

	// Swinging limbs change depth faster than their screen motion can tell.
	static const float kMovingTolerance = 0.05f;

	/** @brief Whether a dry receiver moves on its own. Only the sign of primary depth identifies a mover. */
	bool MovingSurface(float4 plane)
	{
		return plane.w == 0 && plane.y > 0;
	}

	float PeakChannel(float3 color)
	{
		return max(color.r, max(color.g, color.b));
	}

	float3 LegacyF0(float3 specular, float gloss)
	{
		const float dielectric = 0.04f;
		const float maximum = 0.95f;
		specular = max(specular, 0.0f) * dielectric;
		const float peak = PeakChannel(specular);
		return specular * (saturate(gloss) * maximum / max(maximum, peak));
	}

	float ReflectionGloss(float authored, uint controls)
	{
		const float amount = f16tof32(controls);
		const float bias = 2.0f * amount - 1.0f;
		return lerp(authored, bias > 0 ? 1.0f : 0.0f, abs(bias));
	}

	// Use the same material response at the trace grid and the final raster pixel.
	float OpaqueReflectionWeight(float3 reflectance, float gloss, uint controls)
	{
		const float minimumGloss = f16tof32(controls >> 16);
		const float peak = PeakChannel(reflectance);
		if (minimumGloss < 0 || !(peak > 0))
			return 0;
		if (minimumGloss == 0)
			return 1;
		static const float2 kWeakResponse = float2(0.012f, 0.035f);
		static const float2 kStrongResponse = float2(0.04f, 0.22f);
		static const float kStrongGloss = 0.48f;
		static const float kTransition = 0.10f;
		const float strength = smoothstep(kStrongResponse.x, kStrongResponse.y, peak);
		const float cutoff = lerp(minimumGloss, kStrongGloss, strength);
		return smoothstep(kWeakResponse.x, kWeakResponse.y, peak) * smoothstep(cutoff, cutoff + kTransition, gloss);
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
