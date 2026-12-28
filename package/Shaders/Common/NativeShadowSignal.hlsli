#ifndef NATIVE_SHADOW_SIGNAL_HLSLI
#define NATIVE_SHADOW_SIGNAL_HLSLI

static const uint kVisibilityByte = 255u;
static const uint kVisibilityOffset = 3u;
static const uint kOffsetMask = 7u;
static const uint kShadowAvailable = 1u << 30;
static const uint kSunAvailable = 1u << 31;

uint PackShadowSignal(float local, float2 filtered, int2 delta, bool dominant)
{
	const uint3 channels = uint3(round(saturate(float3(local, filtered)) * kVisibilityByte));
	const uint2 offset = uint2(delta + int(kVisibilityOffset));
	return channels.x | (channels.y << 8) | (channels.z << 16) | (offset.x << 24) | (offset.y << 27) |
	       kShadowAvailable | (dominant ? kSunAvailable : 0u);
}

float VisibilityChannel(uint signal, uint shift)
{
	return float((signal >> shift) & kVisibilityByte) / kVisibilityByte;
}

int2 ShadowSourceOffset(uint signal)
{
	return int2((signal >> 24) & kOffsetMask, (signal >> 27) & kOffsetMask) - int(kVisibilityOffset);
}
#endif
