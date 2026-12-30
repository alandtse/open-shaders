#ifndef FORWARD_ILLUMINATION_HLSLI
#define FORWARD_ILLUMINATION_HLSLI

#define FORWARD_RECEIVER_SLOT 28
#define FORWARD_ILLUMINATION_SLOT 29
// Native LLF replaces the raster shadow directory in RT Illumination.
#define FORWARD_OPACITY_SLOT 102

#ifndef __cplusplus
#	include "Common/FrameBuffer.hlsli"
#	include "Common/Math.hlsli"
#	include "Common/SharedData.hlsli"
#	include "Common/RaytracedIllumination.hlsli"

/** @brief Traced indirect light for surfaces drawn after the deferred composite, such as eyes. */
namespace ForwardIllumination
{
#	define FORWARD_REGISTER_IMPL(slot) t##slot
#	define FORWARD_REGISTER(slot) FORWARD_REGISTER_IMPL(slot)
	Texture2DArray<float4> Receivers : register(FORWARD_REGISTER(FORWARD_RECEIVER_SLOT));
	Texture2D<float4> Bounced : register(FORWARD_REGISTER(FORWARD_ILLUMINATION_SLOT));
#	if defined(NATIVE_LLF) && defined(EXTENDED_TRANSLUCENCY)
	Texture2DArray<uint> Opacity : register(FORWARD_REGISTER(FORWARD_OPACITY_SLOT));

	float OpacityAt(uint2 cell, uint layer)
	{
		return asfloat(Opacity.Load(int4(RaytracedIllumination::OpacityTexel(cell), layer, 0)));
	}

	float OpacityResponse(float alpha, uint layer, uint model, float3 view, float3 n, float3 t, float3 b)
	{
		uint3 extent = 0;
		Opacity.GetDimensions(extent.x, extent.y, extent.z);
		float result = -1;
		[branch] if (layer < kIlluminationCacheLayers && all(extent == uint3(kIlluminationCacheSide, kMaterialCacheHeight, kIlluminationCacheLayers))) {
			const float nv = dot(view, n);
			float coordinate = saturate(0.5 * nv + 0.5);
			if (model == 2)
				coordinate = sqrt(saturate(abs(nv) + 0.001));
			else if (model == 3) {
				const float strands = length(cross(view, t)) + length(cross(view, b));
				coordinate = sqrt(saturate(2 * (abs(nv) + 0.001) / max(strands, EPSILON_DIVISION)));
			}
			const float2 grid = float2(alpha, coordinate) * (kOpacitySide - 1);
			const uint2 cell = min(uint2(grid), kOpacitySide - 2);
			const float2 w = grid - cell;
			result = lerp(lerp(OpacityAt(cell, layer), OpacityAt(cell + uint2(1, 0), layer), w.x),
				lerp(OpacityAt(cell + uint2(0, 1), layer), OpacityAt(cell + 1, layer), w.x), w.y);
		}
		return result;
	}
#	endif
#	undef FORWARD_REGISTER
#	undef FORWARD_REGISTER_IMPL

	static const uint kRings = 2;
	static const uint kRingTaps = 8;
	// Game units. Two rings of this spacing reach the eyelids and cheek from anywhere on an eye.
	static const float kRingSpacing = 2.0f;
	static const float kFalloff = 3.0f;

	void AddTap(int2 pixel, float2 invExtent, float offset, float viewDepth, inout float3 light, inout float total)
	{
		const float depth = Receivers.Load(int4(pixel, RaytracedIllumination::kRadiance, 0)).a +
		                    Receivers.Load(int4(pixel, RaytracedIllumination::kWater, 0)).z;
		const float4 bounce = Bounced.Load(int3(pixel, 0));
		if (depth <= 0 || bounce.r < 0 || !any(Receivers.Load(int4(pixel, RaytracedIllumination::kSurface, 0)).xyz != 0))
			return;
		const float2 clip = (float2(pixel) + 0.5f) * invExtent * float2(2, -2) + float2(-1, 1);
		const float4 ray = mul(FrameBuffer::CameraProjInverse[0], float4(clip, 0.5f, 1));
		const float z = depth * abs(normalize(ray.xyz).z);
		const float2 separation = float2(offset, z - viewDepth) / kFalloff;
		const float closeness = 1.0f / (1.0f + dot(separation, separation));
		const float weight = closeness * closeness;
		light += bounce.rgb * weight;
		total += weight;
	}

	/** @brief Indirect light of the opaque surfaces nearest to a main-view pixel. Zero while no traced light is bound. */
	float3 Gather(uint2 pixel, float viewDepth)
	{
		uint2 extent;
		Bounced.GetDimensions(extent.x, extent.y);
		if (any(pixel >= extent))
			return 0;
		const float pixelsPerUnit = 0.5f * extent.y * FrameBuffer::CameraProj[0][1][1] / max(viewDepth, EPSILON_DIVISION);
		float3 light = 0;
		float total = 0;
		const float2 invExtent = rcp(float2(extent));
		AddTap(int2(pixel), invExtent, 0, viewDepth, light, total);
		[loop] for (uint i = 0; i < kRings * kRingTaps; ++i)
		{
			const float offset = kRingSpacing * (i / kRingTaps + 1);
			float2 direction;
			sincos(Math::TAU * i / kRingTaps, direction.y, direction.x);
			const int2 tap = int2(pixel) + int2(round(direction * offset * pixelsPerUnit));
			if (all(tap >= 0) && all(tap < int2(extent)))
				AddTap(tap, invExtent, offset, viewDepth, light, total);
		}
		return light / max(total, EPSILON_WEIGHT_SUM);
	}
}
#endif
#endif
