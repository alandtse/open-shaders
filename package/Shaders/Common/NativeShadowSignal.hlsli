#ifndef NATIVE_SHADOW_SIGNAL_HLSLI
#define NATIVE_SHADOW_SIGNAL_HLSLI

static const uint kDepthMask = 0x7fffu;
static const uint kShadowLevels = 31u;
static const uint kLocalShift = 15u;
static const uint kSunShift = 20u;
static const uint kOffsetXShift = 25u;
static const uint kOffsetYShift = 28u;
static const uint kVisibilityOffset = 3u;
static const uint kOffsetMask = 7u;
static const uint kSunAvailable = 1u << 31;

uint PackShadowSignal(float distanceToEye, float local, float2 filtered, int2 delta, bool dominant)
{
	// An aggregate cannot identify which emitter is blocked. Never brighten an occluded bit or redistribute mixed visibility.
	const float attenuation = local == 1 ? filtered.x : 1;
	const uint2 channels = uint2(round(saturate(float2(attenuation, filtered.y)) * kShadowLevels));
	const uint2 offset = uint2(delta + int(kVisibilityOffset));
	return f32tof16(abs(distanceToEye)) | (channels.x << kLocalShift) | (channels.y << kSunShift) |
	       (offset.x << kOffsetXShift) | (offset.y << kOffsetYShift) | (dominant ? kSunAvailable : 0u);
}

float VisibilityChannel(uint signal, uint shift)
{
	return float((signal >> shift) & kShadowLevels) / kShadowLevels;
}

int2 ShadowSourceOffset(uint signal)
{
	return int2((signal >> kOffsetXShift) & kOffsetMask, (signal >> kOffsetYShift) & kOffsetMask) - int(kVisibilityOffset);
}
#endif
