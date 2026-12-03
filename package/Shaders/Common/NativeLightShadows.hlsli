#ifndef NATIVE_LIGHT_SHADOWS_HLSLI
#define NATIVE_LIGHT_SHADOWS_HLSLI
#include "Common/NativeLightShadowSlot.hlsli"

#ifdef NATIVE_LLF
#include "Common/NativeSurfaceVisibility.hlsli"
#	define NATIVE_LIGHT_REGISTER_IMPL(slot) t##slot
#	define NATIVE_LIGHT_REGISTER(slot) NATIVE_LIGHT_REGISTER_IMPL(slot)
Texture2D<uint> NativeSurfaceWords : register(NATIVE_LIGHT_REGISTER(NATIVE_LIGHT_VISIBILITY_SLOT));
Texture2D<float> NativeLightReceiverDepth : register(NATIVE_LIGHT_REGISTER(NATIVE_LIGHT_RECEIVER_DEPTH_SLOT));
Texture2D<uint> NativeSurfaceClusters : register(NATIVE_LIGHT_REGISTER(NATIVE_LIGHT_HISTORY_CLUSTER_SLOT));
#	undef NATIVE_LIGHT_REGISTER
#	undef NATIVE_LIGHT_REGISTER_IMPL

struct NativeVisibilityContext
{
	uint start;
	uint clusterOffset;
	uint lightCount;
	uint atlasWords;
	bool valid;
};

uint NativeSurfaceLoad(uint offset)
{
	return NativeSurfaceWords.Load(int3(NativeSurfaceTexel(offset), 0));
}

float4 NativeSurfaceLoadRow(uint offset)
{
	return asfloat(uint4(NativeSurfaceLoad(offset), NativeSurfaceLoad(offset + 1u),
		NativeSurfaceLoad(offset + 2u), NativeSurfaceLoad(offset + 3u)));
}

float4x4 NativeSurfaceLoadMatrix(uint offset)
{
	return float4x4(NativeSurfaceLoadRow(offset), NativeSurfaceLoadRow(offset + 4u),
		NativeSurfaceLoadRow(offset + 8u), NativeSurfaceLoadRow(offset + 12u));
}

NativeVisibilityContext PrepareNativeLightVisibility(float3 world, float depth, bool enabled, bool usesWorldDepth = true)
{
	NativeVisibilityContext context = (NativeVisibilityContext)0;
	if (!enabled || !usesWorldDepth || depth <= 0.0f || depth >= 1.0f || !all(isfinite(world)))
		return context;
	uint2 extent, depthExtent, clusterExtent;
	NativeSurfaceWords.GetDimensions(extent.x, extent.y);
	NativeLightReceiverDepth.GetDimensions(depthExtent.x, depthExtent.y);
	NativeSurfaceClusters.GetDimensions(clusterExtent.x, clusterExtent.y);
	if (extent.x != kSurfaceAtlasWidth || extent.y == 0u || any(clusterExtent == 0u))
		return context;
	const uint2 size = uint2(NativeSurfaceLoad(1u), NativeSurfaceLoad(2u));
	context.lightCount = NativeSurfaceLoad(3u);
	context.atlasWords = extent.x * extent.y;
	if (any(size == 0u) || any(size > depthExtent) || context.lightCount > kMaxLightVisibilitySlots ||
		kSurfaceHeaderWords + size.x * size.y >= context.atlasWords)
		return context;

	// Reproject the current absolute-world receiver into the completed
	// publication's camera. Never use a previous mask at current pixel XY.
	const float3 adjust = asfloat(uint3(NativeSurfaceLoad(52u), NativeSurfaceLoad(53u), NativeSurfaceLoad(54u)));
	const float3 relative = world - adjust;
	const float4 clip = mul(NativeSurfaceLoadMatrix(4u), float4(relative, 1.0f));
	if (!all(isfinite(clip)) || clip.w <= 1e-8f)
		return context;
	const float3 ndc = clip.xyz / clip.w;
	const float2 uv = ndc.xy * float2(0.5f, -0.5f) + 0.5f;
	if (any(uv < 0.0f) || any(uv >= 1.0f) || ndc.z <= 0.0f || ndc.z >= 1.0f)
		return context;
	const uint2 pixel = uint2(uv * float2(size));
	const float z = NativeLightReceiverDepth.Load(int3(pixel, 0));
	if (!isfinite(z) || z <= 0.0f || z >= 1.0f)
		return context;
	const float2 oldClip = (float2(pixel) + 0.5f) / float2(size) * float2(2.0f, -2.0f) + float2(-1.0f, 1.0f);
	const float4 view = mul(NativeSurfaceLoadMatrix(20u), float4(oldClip, z, 1.0f));
	if (!all(isfinite(view)) || abs(view.w) < 1e-8f)
		return context;
	const float4 old = mul(NativeSurfaceLoadMatrix(36u), float4(view.xyz / view.w, 1.0f));
	if (!all(isfinite(old)) || abs(old.w) < 1e-8f)
		return context;
	const float3 oldRelative = old.xyz / old.w;
	// Reject disocclusions, mismatched depth and camera-history edges.
	if (length(oldRelative - relative) > max(2.0f, length(relative) * 0.002f))
		return context;
	uint cluster;
	if (!LightLimitFix::NativeClusterWorldIndex(NativeSurfaceClusters, oldRelative + adjust, cluster))
		return context;
	const uint start = NativeSurfaceLoad(kSurfaceHeaderWords + pixel.y * size.x + pixel.x);
	const uint payloadStart = kSurfaceHeaderWords + size.x * size.y;
	if (start < payloadStart || start >= context.atlasWords)
		return context;
	context.start = start;
	context.clusterOffset = LightLimitFix::NativeClusterOffset(cluster);
	context.valid = true;
	return context;
}

bool NativeLightVisibility(uint index, uint2 token, NativeVisibilityContext context, out float value)
{
	value = 1.0f;
	if (!context.valid || index == kNoLightShadow || index >= context.lightCount ||
		index >= LightLimitFix::kClusterLightLimit || all(token == 0u))
		return false;
	const uint2 oldToken = uint2(NativeSurfaceLoad(kSurfaceTokenStart + 2u * index),
		NativeSurfaceLoad(kSurfaceTokenStart + 2u * index + 1u));
	if (any(token != oldToken))
		return false;
	const uint word = index >> 5u;
	const uint maskOffset = context.clusterOffset + 1u + 2u * word;
	const uint membership = NativeSurfaceClusters.Load(int3(LightLimitFix::NativeClusterTexel(maskOffset), 0));
	const uint bit = 1u << (index & 31u);
	if ((membership & bit) == 0u)
		return false;
	const uint preceding = word != 0u ?
		NativeSurfaceClusters.Load(int3(LightLimitFix::NativeClusterTexel(maskOffset - 1u), 0)) : 0u;
	const uint ordinal = preceding + countbits(membership & (bit - 1u));
	const uint offset = context.start + (ordinal >> 5u);
	if (offset >= context.atlasWords)
		return false;
	value = (NativeSurfaceLoad(offset) & (1u << (ordinal & 31u))) == 0u ? 1.0f : 0.0f;
	return true;
}

float NativeSurfaceShadowStrength(float distance, float radius)
{
	const float reach = radius * kNativeSurfaceShadowReach;
	return saturate((reach - distance) / max(reach * kRayTracedFade, 1e-4f));
}

#else
struct NativeVisibilityContext
{
	uint unused;
};
NativeVisibilityContext PrepareNativeLightVisibility(float3 world, float depth, bool enabled, bool usesWorldDepth = true)
{
	return (NativeVisibilityContext)0;
}
#endif
#endif
