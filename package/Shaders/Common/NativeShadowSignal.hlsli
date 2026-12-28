#ifndef NATIVE_SHADOW_SIGNAL_HLSLI
#define NATIVE_SHADOW_SIGNAL_HLSLI

static const uint kDepthMask = 0x7fffu;
static const uint kSunMask = 31u;
static const uint kShadowLevels = kSunMask - 1u;
static const uint kLocalShift = 15u;
static const uint kLocalBits = 5u;
static const uint kLocalMask = (1u << kLocalBits) - 1u;
static const uint kDirectionBits = 3u;
static const uint kDirectionMask = (1u << kDirectionBits) - 1u;
static const uint kBlendLevels = kLocalMask >> kDirectionBits;
static const float kMaxShadowBlend = 0.5f;
static const uint kAxialCount = 4;
static const int2 kShadowDirections[] = {
	int2(-1, 0), int2(0, -1), int2(1, 0), int2(0, 1),
	int2(-1, -1), int2(1, -1), int2(1, 1), int2(-1, 1)
};
static const uint kSunShift = 20u;
static const uint kOffsetXShift = 25u;
static const uint kOffsetYShift = 28u;
static const uint kVisibilityOffset = 3u;
static const uint kOffsetMask = 7u;
static const uint kDoubleStride = 1u << 31;

uint ShadowEdge(uint direction, float amount)
{
	const uint weight = uint(round(saturate(amount / kMaxShadowBlend) * kBlendLevels));
	return weight ? (weight << kDirectionBits) | direction : 0u;
}

float ShadowBlend(uint edge)
{
	return float(edge >> kDirectionBits) * (kMaxShadowBlend / kBlendLevels);
}

uint PackShadowSignal(float distanceToEye, uint edge, float sun, int2 delta, uint stride, bool dominant)
{
	const uint depth = f32tof16(abs(distanceToEye));
	const uint visibility = dominant ? 1u + uint(round(saturate(sun) * kShadowLevels)) : 0u;
	const uint2 offset = uint2(delta + int(kVisibilityOffset));
	return depth | (edge << kLocalShift) | (visibility << kSunShift) |
	       (offset.x << kOffsetXShift) | (offset.y << kOffsetYShift) | (stride > 1u ? kDoubleStride : 0u);
}

int2 ShadowSourceOffset(uint signal)
{
	return int2((signal >> kOffsetXShift) & kOffsetMask, (signal >> kOffsetYShift) & kOffsetMask) - int(kVisibilityOffset);
}
#endif
