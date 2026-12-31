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
	RTI_CONST kOpacitySide = 128u;
	RTI_CONST kOpacityFirstRow = kIlluminationCacheSide + 1u;
	RTI_CONST kMaterialCacheHeight = kOpacityFirstRow + kOpacitySide * kOpacitySide / kIlluminationCacheSide;
	RTI_CONST kIlluminationInputLayers = 3u;
	RTI_CONST kIlluminationRRInputLayers = 6u;
	RTI_CONST kIlluminationMaterialLayers = 7u;
	RTI_CONST kMaterialControl = 1u << 3u;
	RTI_CONST kCoverageControl = 1u << 4u;
	// ReceiverControls.x stores the signal mask (including AO at bit 8) below the view.
	RTI_CONST kMaterialViewShift = 16u;
	RTI_CONST kMaterialParallax = 1u;
	RTI_CONST kMaterialComplex = 2u;
	RTI_CONST kMaterialHeightBlend = 4u;
	RTI_CONST kMaterialHeightShadows = 8u;
	RTI_CONST kMaterialWarpingFix = 16u;
	RTI_CONST kMaterialTerrainParallax = 32u;
	RTI_CONST kViewAlbedo = 1u;
	RTI_CONST kViewMetallic = 2u;
	RTI_CONST kViewRoughness = 3u;
	RTI_CONST kViewAO = 4u;
	RTI_CONST kViewEmission = 5u;
	RTI_CONST kViewResolution = 6u;
	RTI_CONST kViewMip = 7u;
	RTI_CONST kViewFallback = 8u;
	RTI_CONST kViewHeight = 9u;
	RTI_CONST kViewPrimaryMatch = 10u;
	RTI_CONST kIlluminationWaterAreas = 8u;
RTI_CONST kWaterTileAxis = 8u;
RTI_CONST kWaterTileCount = kWaterTileAxis * kWaterTileAxis;
#undef RTI_CONST
#ifdef __cplusplus
}
#else
namespace RaytracedIllumination
{
	uint2 OpacityTexel(uint2 p)
	{
		const uint index = p.y * kOpacitySide + p.x;
		return uint2(index % kIlluminationCacheSide, kOpacityFirstRow + index / kIlluminationCacheSide);
	}

	static const uint kRadiance = 0u;
	static const uint kSurface = 1u;
	static const uint kWater = 2u;
	static const uint kSpecularDepthDelta = 3u;
	static const uint kMotion = 4u;
	static const uint kWaterMotionDepth = 5u;
	static const uint kMaterialLighting = 6u;
	// Prepare writes negative values for visibility. DX12 replaces them with a composite operation.
	static const float kDirectHandoff = -2.0f;
	static const float kDirectVisibility = -1.0f;
	static const float kPhysicalLighting = 1.0f;
	static const float kMaterialPreview = 2.0f;
	static const float kAddDirect = 3.0f;
// Dry pixels reuse the water guide for diffuse RGB and reflected blue. Motion.w and
// SpecularDepthDelta.z hold reflected red and green. Water.y retains the mover sign.
static const float kResolvedOpaque = 2.0f;

bool HasOpaqueResponse(float4 plane)
{
	return plane.w == 0 && abs(plane.y) == kResolvedOpaque;
}
	static const float kMaxDistance = 60000.0f;
	static const float kCacheCell = 1.0f;
	static const uint kNormalMask = 31u;
	static const uint kStableRadiance = 1u << 31u;
	static const float kMissingSurface = -3.0f;

	// ReceiverDepth stores signed radial distance, with negative values for movers.
	float PrimaryDistance(uint bits)
	{
		const float radial = abs(asfloat(bits));
		return isfinite(radial) && radial < kMaxDistance ? radial : 0;
	}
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
