#ifndef NATIVE_LIGHT_SHADOWS_HLSLI
#define NATIVE_LIGHT_SHADOWS_HLSLI
#include "Common/NativeLightShadowSlot.hlsli"
#ifdef NATIVE_LLF
#include "Common/NativeShadowRT.hlsli"
#	define NATIVE_LIGHT_REGISTER_IMPL(slot) t##slot
#	define NATIVE_LIGHT_REGISTER(slot) NATIVE_LIGHT_REGISTER_IMPL(slot)
Texture2DArray<uint> NativeLightShadowWords : register(NATIVE_LIGHT_REGISTER(NATIVE_LIGHT_VISIBILITY_SLOT));
Texture2D<float> NativeLightReceiverDepth : register(NATIVE_LIGHT_REGISTER(NATIVE_LIGHT_RECEIVER_DEPTH_SLOT));
#	undef NATIVE_LIGHT_REGISTER
#	undef NATIVE_LIGHT_REGISTER_IMPL

// The last array slice carries the producer camera and indexed emitter tokens.
struct NativeVisibilityContext
{
	uint2 pixel;
	uint width;
	uint wordCount;
	uint lightCount;
	bool valid;
	bool rasterEnabled;
};

uint SurfaceMetadata(uint index, uint width, uint slice)
{
	return NativeLightShadowWords.Load(int4(index % width, index / width, slice, 0));
}

float4 SurfaceMetadataVector(uint index, uint width, uint slice)
{
	return asfloat(uint4(SurfaceMetadata(index, width, slice), SurfaceMetadata(index + 1u, width, slice),
		SurfaceMetadata(index + 2u, width, slice), SurfaceMetadata(index + 3u, width, slice)));
}

float4x4 SurfaceMetadataMatrix(uint index, uint width, uint slice)
{
	return float4x4(SurfaceMetadataVector(index, width, slice), SurfaceMetadataVector(index + 4u, width, slice),
		SurfaceMetadataVector(index + 8u, width, slice), SurfaceMetadataVector(index + 12u, width, slice));
}

NativeVisibilityContext PrepareNativeLightVisibility(uint2 pixel, float depth, bool enabled, bool usesWorldDepth = true)
{
	NativeVisibilityContext context = (NativeVisibilityContext)0;
	context.rasterEnabled = enabled;
	[branch] if (enabled && usesWorldDepth && depth > 0.0 && depth < 1.0)
	{
		uint3 extent;
		NativeLightShadowWords.GetDimensions(extent.x, extent.y, extent.z);
		uint2 depthExtent;
		NativeLightReceiverDepth.GetDimensions(depthExtent.x, depthExtent.y);
		if (extent.z < 2u || any(pixel >= extent.xy) || any(extent.xy > depthExtent))
			return context;
		const uint slice = extent.z - 1u;
		if (SurfaceMetadata(0u, extent.x, slice) != kSurfacePublicationMagic)
			return context;
		const float2 ndc = (float2(pixel) + 0.5f) * 2.0f / float2(extent.xy) - 1.0f;
		float4 current = mul(FrameBuffer::CameraProjInverse[0], float4(ndc.x, -ndc.y, depth, 1.0f));
		if (!all(isfinite(current)) || abs(current.w) < 1e-8f)
			return context;
		const float4 world = mul(FrameBuffer::CameraViewInverse[0], float4(current.xyz / current.w, 1.0f));
		if (!all(isfinite(world)) || abs(world.w) < 1e-8f)
			return context;
		const float3 oldRelative = world.xyz / world.w + FrameBuffer::CameraPosAdjust[0].xyz -
			SurfaceMetadataVector(4u, extent.x, slice).xyz;
		const float4 projected = mul(SurfaceMetadataMatrix(8u, extent.x, slice), float4(oldRelative, 1.0f));
		if (!all(isfinite(projected)) || projected.w <= 1e-8f)
			return context;
		const float3 oldNdc = projected.xyz / projected.w;
		const float2 uv = oldNdc.xy * float2(0.5f, -0.5f) + 0.5f;
		if (any(uv < 0.0f) || any(uv >= 1.0f) || oldNdc.z <= 0.0f || oldNdc.z >= 1.0f)
			return context;
		const uint2 oldPixel = uint2(uv * float2(extent.xy));
		const float z = NativeLightReceiverDepth.Load(int3(oldPixel, 0));
		if (z <= 0.0f || z >= 1.0f)
			return context;
		const float4x4 inverseProjection = SurfaceMetadataMatrix(24u, extent.x, slice);
		const float4 expected = mul(inverseProjection, float4(oldNdc, 1.0f));
		float2 sampleNdc = (float2(oldPixel) + 0.5f) * 2.0f / float2(extent.xy) - 1.0f;
		sampleNdc.y = -sampleNdc.y;
		const float4 observed = mul(inverseProjection, float4(sampleNdc, z, 1.0f));
		if (!all(isfinite(expected)) || !all(isfinite(observed)) || abs(expected.w) < 1e-8f || abs(observed.w) < 1e-8f)
			return context;
		const float3 expectedView = expected.xyz / expected.w;
		const float3 observedView = observed.xyz / observed.w;
		context.valid = distance(expectedView, observedView) <= max(2.0f, length(expectedView) * 0.002f);
		context.pixel = oldPixel;
		context.width = extent.x;
		context.wordCount = slice;
		context.lightCount = SurfaceMetadata(1u, extent.x, slice);
	}
	return context;
}

bool NativeLightVisibility(uint index, NativeVisibilityContext context, out float value)
{
	bool valid = context.valid && index != kNoLightShadow && index < context.lightCount &&
		index < SharedData::lightLimitFixSettings.ClusteredLightCount && (index >> 5u) < context.wordCount;
	uint word = 0u;
	[branch] if (valid) {
		const uint base = kSurfaceHeaderWords + 2u * index;
		const uint2 oldToken = uint2(SurfaceMetadata(base, context.width, context.wordCount),
			SurfaceMetadata(base + 1u, context.width, context.wordCount));
		const uint2 token = uint2(asuint(LightLimitFix::lights[index].positionWS[0].w),
			asuint(LightLimitFix::lights[index].positionWS[1].w));
		valid = any(token != 0u) && all(token == oldToken);
		if (valid)
			word = NativeLightShadowWords.Load(int4(context.pixel, index >> 5u, 0));
	}
	value = (word & (1u << (index & 31u))) == 0u ? 1.0 : 0.0;
	return valid;
}
bool ResolveNativeLightVisibility(uint index, NativeVisibilityContext context, float3 receiver, float3 emitter, uint eye, out float value)
{
	if (NativeLightVisibility(index, context, value))
		return true;
	if (!context.rasterEnabled)
		return false;

	const float3 start = FrameBuffer::WorldToView(receiver, true, eye);
	float3 end = FrameBuffer::WorldToView(emitter, true, eye);
	const float nearDepth = LightLimitFix::CONTACT_SHADOW_MIN_RAY_DEPTH;
	if (start.z <= nearDepth)
		return false;
	if (end.z < nearDepth)
		end = lerp(start, end, (start.z - nearDepth) / (start.z - end.z));

	const LightLimitFix::ContactShadowRay ray = LightLimitFix::GetContactShadowRay(start, end, eye);
	const uint maxSteps = 24;
	const uint steps = LightLimitFix::GetContactShadowPixelLimitedSteps(ray, maxSteps);
	[loop] for (uint i = 0; i < steps; ++i)
	{
		float t = ray.tMax * ((float(i) + 0.5) / float(steps));
		float2 uv = ray.uvOrigin + t * ray.uvDelta;
		if (any(uv < 0.0) || any(uv >= 1.0))
			break;
		float z = LightLimitFix::GetContactShadowRayDepth(ray, t);
		float2 depths = LightLimitFix::GetContactShadowSceneDepths(uv, eye);
		float bias = max(0.5, z * 0.001);
		if (z > depths.x + bias && z < depths.y + 4.0 * bias) {
			value = 0.0;
			break;
		}
	}
	return true;
}
#else
struct NativeVisibilityContext
{
	uint unused;
};
NativeVisibilityContext PrepareNativeLightVisibility(uint2 pixel, float depth, bool enabled, bool usesWorldDepth = true)
{
	return (NativeVisibilityContext)0;
}
bool NativeLightVisibility(uint index, NativeVisibilityContext context, out float value)
{
	value = 1.0;
	return false;
}
#endif
#endif
