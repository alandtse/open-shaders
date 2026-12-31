#ifndef DIRECT_LIGHTING_HLSLI
#define DIRECT_LIGHTING_HLSLI

#include "Common/DirectLightingABI.hlsli"

/** @brief Traced visibility that replaces shadow maps while bound. RGB scales the summed lamps, A scales the sun. */
namespace DirectLighting
{
#define DIRECT_REGISTER_IMPL(slot) t##slot
#define DIRECT_REGISTER(slot) DIRECT_REGISTER_IMPL(slot)
	Texture2DArray<float4> ScreenVisibility : register(DIRECT_REGISTER(DIRECT_LIGHTING_SCREEN_SLOT));
	Texture2DArray<float4> VolumeVisibility : register(DIRECT_REGISTER(DIRECT_LIGHTING_VOLUME_SLOT));
#undef DIRECT_REGISTER
#undef DIRECT_REGISTER_IMPL

#if !defined(RAYTRACED_ILLUMINATION)
	static const float ReceiverTolerance = 0.02;
	static const float ReceiverToleranceFloor = 4.0;
#endif

	bool UnshadowedExtent(uint3 extent)
	{
#if defined(RAYTRACED_ILLUMINATION) || defined(DIRECT_LIGHTING_CONSUMER)
		return all(extent == uint3(1, 1, kDirectUnshadowedSlices));
#else
		return false;
#endif
	}

	/** @brief Direct light without ray visibility uses a small options-only array. */
	bool IsUnshadowed()
	{
#if defined(RAYTRACED_ILLUMINATION) || defined(DIRECT_LIGHTING_CONSUMER)
		uint3 extent;
		VolumeVisibility.GetDimensions(extent.x, extent.y, extent.z);
		return UnshadowedExtent(extent);
#else
		return false;
#endif
	}

	/** @brief True while traced visibility is bound. The extent check rejects textures left in the slot by another pass. */
	bool IsActive()
	{
#if defined(NATIVE_LLF) || defined(DIRECT_LIGHTING_CONSUMER)
		uint3 extent;
		VolumeVisibility.GetDimensions(extent.x, extent.y, extent.z);
		return (extent.x == kDirectVolumeSide && extent.z == kDirectVolumeSlices) || UnshadowedExtent(extent);
#else
		return false;
#endif
	}

	float4 Options()
	{
		const int4 location = IsUnshadowed() ? int4(0, 0, 0, 0) : int4(kDirectOptionsTexel, 0, kDirectVolumeOriginSlice, 0);
		return VolumeVisibility.Load(location);
	}

	/** @brief Strength of shadows between the bumps of one surface. Valid only while traced visibility is bound. */
	float MicroShadowStrength()
	{
		return Options().x;
	}

	/** @brief Share of an interior's unshadowed directional fill that remains while traced light replaces it. */
	float AuthoredFill()
	{
		float fill = 1.0;
		[branch] if (IsActive())
			fill = Options().z;
		return fill;
	}

	/** @brief Visibility of a bump tilted away from its surface. */
	float MicroShadow(float3 shadingNormal, float3 surfaceNormal, float3 lightDirection, float strength)
	{
		const float openness = saturate(dot(shadingNormal, surfaceNormal));
		return lerp(1.0, saturate(dot(surfaceNormal, lightDirection) + 2.0 * openness * openness - 1.0), strength);
	}

	/** @brief Flat triangle normal, as seen by the tracer. */
	float3 FaceNormal(float3 positionDdx, float3 positionDdy, float3 vertexNormal)
	{
		const float3 face = cross(positionDdx, positionDdy);
		const float lengthSquared = dot(face, face);
		if (!(lengthSquared > 0.0))
			return vertexNormal;
		const float3 normal = face * rsqrt(lengthSquared);
		return dot(normal, vertexNormal) < 0.0 ? -normal : normal;
	}

	/** @brief Keeps a blocked lamp behind or edge-on to a surface from lighting its bumps through the shared visibility. */
	float BumpLimit(float3 shadingNormal, float3 surfaceNormal, float3 lightDirection, float3 visibility)
	{
		static const float shadowedGain = 1.5;
		static const float litGain = 8.0;
		static const float minimumFacing = 1e-3;
		const float arriving = min(visibility.r, min(visibility.g, visibility.b));
		const float gain = lerp(shadowedGain, litGain, arriving * arriving * arriving * arriving);
		return saturate(gain * saturate(dot(surfaceNormal, lightDirection)) / max(dot(shadingNormal, lightDirection), minimumFacing));
	}

	/** @brief Finds the cells around a position. Returns false outside the cascade. */
	bool LocateCell(uint cascade, float3 worldPosition, out int3 base, out float3 fraction)
	{
		const float3 low = VolumeVisibility.Load(int4(cascade * 2, 0, kDirectVolumeOriginSlice, 0)).xyz;
		const float3 high = VolumeVisibility.Load(int4(cascade * 2 + 1, 0, kDirectVolumeOriginSlice, 0)).xyz;
		const int3 origin = int3(round(high)) * int(kDirectOriginRadix) + int3(round(low));
		const float3 cell = worldPosition / DirectVolumeCell(cascade) - 0.5;
		base = int3(floor(cell));
		fraction = cell - float3(base);
		return all(base >= origin) && all(base + 1 < origin + int(kDirectVolumeSide));
	}

	bool SampleCascade(uint cascade, uint firstSlice, float3 worldPosition, out float4 visibility)
	{
		visibility = 0.0;
		const int side = int(kDirectVolumeSide);
		int3 base;
		float3 fraction;
		if (!LocateCell(cascade, worldPosition, base, fraction))
			return false;
		[unroll] for (uint corner = 0; corner < 8; ++corner)
		{
			const int3 offset = int3(corner & 1, (corner >> 1) & 1, corner >> 2);
			const int3 wrapped = ((base + offset) % side + side) % side;
			const float3 weight = lerp(1.0 - fraction, fraction, float3(offset));
			visibility += weight.x * weight.y * weight.z * VolumeVisibility.Load(int4(wrapped.xy, wrapped.z + int(cascade) * side + int(firstSlice), 0));
		}
		visibility = saturate(visibility);
		return true;
	}

	/** @brief Samples the finest cascade that holds a position. */
	float4 SampleFinest(uint firstSlice, float3 worldPosition)
	{
		float4 value;
		[branch] if (SampleCascade(0, firstSlice, worldPosition, value)) return value;
		[branch] if (SampleCascade(1, firstSlice, worldPosition, value)) return value;
		[branch] if (SampleCascade(2, firstSlice, worldPosition, value)) return value;
		return firstSlice == 0 ? float4(1.0, 1.0, 1.0, Options().w) : 0.0;
	}

	/** @brief Visibility at an absolute world position, for particles, fog, water and the viewmodel. */
	float4 SampleVolume(float3 worldPosition)
	{
		[branch] if (IsUnshadowed())
			return 1.0;
		return SampleFinest(0, worldPosition);
	}

	/** @brief Distance to step off a surface so that the cells around it lie in front of it. */
	float SurfaceOffset(float3 worldPosition)
	{
		[branch] if (IsUnshadowed())
			return 0.0;
		int3 base;
		float3 fraction;
		const uint coarsest = kDirectVolumeCascades - 1;
		[unroll] for (uint cascade = 0; cascade < coarsest; ++cascade)
		{
			[branch] if (LocateCell(cascade, worldPosition, base, fraction)) return 0.5 * DirectVolumeCell(cascade);
		}
		return 0.5 * DirectVolumeCell(coarsest);
	}

	/** @brief Hue of the sun after glass at an absolute world position. */
	float3 SunTint(float3 worldPosition)
	{
		static const float darkSun = 0.004;
		float3 tint = 1.0;
		[branch] if (IsActive() && Options().y > 0.0)
		{
			const float4 sun = SampleFinest(kDirectVolumeSunSlice, worldPosition);
			const float peak = max(sun.r, max(sun.g, sun.b));
			if (peak > darkSun)
				tint = sun.rgb / peak;
		}
		return tint;
	}

	float3 LampVisibility(float3 worldPosition)
	{
		float3 visibility = 1.0;
		[branch] if (IsActive())
			visibility = SampleVolume(worldPosition).rgb;
		return visibility;
	}

	/** @brief Lamp visibility for a main-view surface that is not itself traced. Mirrored cameras keep full light. */
	float3 LampVisibility(float3 worldPosition, bool mainView)
	{
		float3 visibility = 1.0;
		[branch] if (mainView)
			visibility = LampVisibility(worldPosition);
		return visibility;
	}

	/** @brief Mean sun visibility between two absolute world positions. */
	float SunVisibility(float3 start, float3 end, float noise)
	{
		static const uint steps = 4;
		float visibility = 0.0;
		[unroll] for (uint i = 0; i < steps; ++i)
			visibility += SampleVolume(lerp(start, end, (float(i) + noise) / steps)).a;
		return visibility / steps;
	}

	/** @brief Opaque draws use the primary DXR pixel. Forward layers and the viewmodel sample the world volume. */
	float4 SampleSurface(uint2 pixel, float3 cameraRelativePosition, float3 worldPosition, bool volumeOnly, out float3 sunTint, out uint owner)
	{
		owner = 0u;
		[branch] if (IsUnshadowed())
		{
			sunTint = 1.0;
			return 1.0;
		}
#if !defined(RAYTRACED_ILLUMINATION)
		const float viewDistance = length(cameraRelativePosition);
#endif
		[branch] if (!volumeOnly)
		{
			uint3 extent;
			ScreenVisibility.GetDimensions(extent.x, extent.y, extent.z);
			[branch] if (all(pixel < extent.xy) && extent.z == kDirectScreenSlices)
			{
				const float4 traced = ScreenVisibility.Load(int4(pixel, kDirectScreenDistanceSlice, 0));
#if defined(RAYTRACED_ILLUMINATION)
				const float primary = traced.x;
				owner = primary > 0 && isfinite(primary) ? uint(traced.y) : 0u;
				sunTint = traced.z < 0 ? float3(-traced.z - kDirectTintTag, 1, traced.w) :
					traced.w < 0 ? float3(traced.z, -traced.w - kDirectTintTag, 1) : float3(1, traced.zw);
				if (primary > 0 && isfinite(primary))
#else
				sunTint = traced.yzw;
				if (traced.x > 0.0 && abs(traced.x - viewDistance) < ReceiverTolerance * viewDistance + ReceiverToleranceFloor)
#endif
					return ScreenVisibility.Load(int4(pixel, kDirectScreenVisibilitySlice, 0));
			}
#if defined(RAYTRACED_ILLUMINATION)
			// A submitted primary miss is unoccluded. Only missing screen data uses the volume.
			if (extent.z == kDirectScreenSlices)
			{
				sunTint = 1.0;
				return 1.0;
			}
#endif
		}
#if defined(RAYTRACED_ILLUMINATION)
		const float viewDistance = length(cameraRelativePosition);
#endif
		const float3 towardCamera = -cameraRelativePosition / max(viewDistance, 1e-3);
		const float3 position = worldPosition + towardCamera * min(SurfaceOffset(worldPosition), viewDistance);
		sunTint = SunTint(position);
		return SampleVolume(position);
	}
}
#endif
