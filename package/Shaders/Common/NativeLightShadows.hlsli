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

// Additional receiver inheritance is a fixed world-space normal distance,
// not a camera-depth bias or an expansion of the caster acceleration structures.
static const float kNativeOutwardReceiverThickness = 1.0f;

bool NativeReceiverViewPosition(uint2 pixel, uint2 extent, float depth, out float3 position)
{
	position = 0.0f;
	if (!isfinite(depth) || depth <= 0.0f || depth >= 1.0f)
		return false;
	float2 clip = 2.0f * (float2(pixel) + 0.5f) / float2(extent) - 1.0f;
	clip.y = -clip.y;
	const float4 view = mul(FrameBuffer::CameraProjInverse[0], float4(clip, depth, 1.0f));
	if (!all(isfinite(view)) || abs(view.w) < 1e-8f)
		return false;
	position = view.xyz / view.w;
	return all(isfinite(position));
}

// The active receiver ABI publishes depth, not triangle normals. Recover a
// local geometric plane from the DXR depth neighborhood, never the material's
// shading normal. Reject missing, degenerate or inconsistent neighborhoods.
bool NativeOutwardReceiverMatch(uint2 pixel, uint2 extent, float nativeDepth, float rasterDepth)
{
	if (any(pixel == 0u) || any(pixel + 1u >= extent))
		return false;
	const uint2 left = pixel - uint2(1u, 0u);
	const uint2 right = pixel + uint2(1u, 0u);
	const uint2 up = pixel - uint2(0u, 1u);
	const uint2 down = pixel + uint2(0u, 1u);
	float3 center, raster, l, r, u, d;
	if (!NativeReceiverViewPosition(pixel, extent, nativeDepth, center) ||
		!NativeReceiverViewPosition(pixel, extent, rasterDepth, raster) ||
		!NativeReceiverViewPosition(left, extent, NativeLightReceiverDepth.Load(int3(left, 0)), l) ||
		!NativeReceiverViewPosition(right, extent, NativeLightReceiverDepth.Load(int3(right, 0)), r) ||
		!NativeReceiverViewPosition(up, extent, NativeLightReceiverDepth.Load(int3(up, 0)), u) ||
		!NativeReceiverViewPosition(down, extent, NativeLightReceiverDepth.Load(int3(down, 0)), d))
		return false;
	float3 n0 = cross(r - center, d - center);
	float3 n1 = cross(center - l, center - u);
	const float n0Squared = dot(n0, n0);
	const float n1Squared = dot(n1, n1);
	if (!isfinite(n0Squared) || !isfinite(n1Squared) || n0Squared <= 1e-12f || n1Squared <= 1e-12f)
		return false;
	n0 *= rsqrt(n0Squared);
	n1 *= rsqrt(n1Squared);
	// Do not extend through a detected silhouette or a folded depth plane.
	if (dot(n0, n1) < 0.999f)
		return false;
	float3 normal = normalize(n0 + n1);
	// Orient the geometric plane toward the camera-visible side.
	if (dot(normal, -center) < 0.0f)
		normal = -normal;
	const float outward = dot(raster - center, normal);
	return isfinite(outward) && outward > 0.0f && outward <= kNativeOutwardReceiverThickness;
}

// Full-density, current-frame visibility. Validate the matching receiver
// once outside the light loop, then read one bit for each applicable light.
struct NativeVisibilityContext
{
	uint2 pixel;
	uint wordCount;
	bool valid;
	bool rasterEnabled;
};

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
		if (all(pixel < extent.xy) && all(pixel < depthExtent) && extent.z != 0u) {
			float z = NativeLightReceiverDepth.Load(int3(pixel, 0));
			float distance = SharedData::GetScreenDepth(depth);
			const float nativeDistance = SharedData::GetScreenDepth(z);
			const bool nativeValid = z > 0.0 && z < 1.0 && isfinite(nativeDistance) && isfinite(distance);
			context.valid = nativeValid &&
			                abs(nativeDistance - distance) <= max(2.0, abs(distance) * 0.002);
			// Preserve the existing exact-match fast path. Only a raster receiver
			// in front of the DXR surface may inherit its shadows via the envelope.
			[branch] if (!context.valid && nativeValid && distance < nativeDistance)
				context.valid = NativeOutwardReceiverMatch(pixel, depthExtent, z, depth);
			context.pixel = pixel;
			context.wordCount = extent.z;
		}
	}
	return context;
}

bool NativeLightVisibility(uint index, NativeVisibilityContext context, out float value)
{
	const bool valid = context.valid && index != kNoLightShadow && index < kMaxLightVisibilitySlots && (index >> 5u) < context.wordCount;
	uint word = 0u;
	[branch] if (valid)
		word = NativeLightShadowWords.Load(int4(context.pixel, index >> 5u, 0));
	value = (word & (1u << (index & 31u))) == 0u ? 1.0 : 0.0;
	return valid;
}
// The per-light mask stores binary occlusion; apply the radius fade at consumption.
float NativeSurfaceShadowStrength(float distance, float radius)
{
	const float reach = radius * kNativeSurfaceShadowReach;
	// Curve 1.0: linear over the outer half of the shadow radius.
	return saturate((reach - distance) / max(reach * kRayTracedFade, 1e-4f));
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
