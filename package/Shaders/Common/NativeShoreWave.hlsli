#ifndef NATIVE_SHORE_WAVE_HLSLI
#define NATIVE_SHORE_WAVE_HLSLI

#ifdef __cplusplus
namespace DX12
{
#	define SHORE_CONST inline constexpr unsigned
#else
#	include "Common/Math.hlsli"
#	include "Common/SharedData.hlsli"
#	define SHORE_CONST static const uint
#endif
	SHORE_CONST kShoreCount = 8;
	SHORE_CONST kShoreSlot = 11;
#undef SHORE_CONST

	struct ShorePlacement
	{
		float4 baseScale;
		float4 rotation;
	};
#ifdef __cplusplus
}
#else
cbuffer Shores : register(b11)
{
	float4 ShoreControls;
	ShorePlacement ShoreSources[kShoreCount];
};

namespace NativeShoreWave
{
	static const float2 stripSize = float2(4400, 1600);
	static const float2 stripOrigin = float2(0.5, 0.25);
	static const float curveRise = 250;
	static const float curveRadius = 2700;
	static const float radius = 2600;
	static const float depthTolerance = 96;
	static const float2 visibleRange = float2(3400, 5900);

	float Strength()
	{
		const float maxAmplitude = 2.0f;
		const float mirror = saturate(SharedData::lightLimitFixSettings.WaterReflectionStrength);
		return min(maxAmplitude, max(0, SharedData::csUtilitySettings.waterWaveAmplitude)) * (1.0f - mirror);
	}

	float2 Local(float2 p, float2 axis)
	{
		return float2(dot(p, axis), dot(p, float2(-axis.y, axis.x)));
	}

	// Derivative of smoothstep with respect to its normalized argument.
	float2 RampSlope(float2 t)
	{
		t = saturate(t);
		return 6 * t * (1 - t);
	}

	float Lift(float3 world, float time, out float2 gradient)
	{
		gradient = 0;
		const float2 delta = world.xy - FrameBuffer::CameraPosAdjust[0].xy;
		const float distance = length(delta);
		if (distance >= visibleRange.y || Strength() <= 0)
			return 0;
		const float2 edgeFade = float2(0.1, 0.18);
		const float2 frequency = float2(0.0065, 0.0095);
		const float2 stagger = float2(0.381966, 0.707107);
		const float2 rates = float2(0.48, 0.68);
		const float2 pulseTimes = float2(0.16, 0.63);
		const float2 sway = float2(0.28, 0.34);
		const float2 drift = float2(0.002, 0.0014);
		const float2 riseRange = float2(-0.2, 1.0);
		const float crest = 62;
		float lift = 0;
		[loop] for (uint i = 0; i < uint(ShoreControls.x); ++i)
		{
			const ShorePlacement rig = ShoreSources[i];
			const float3 offset = (world - rig.baseScale.xyz) / rig.baseScale.w;
			if (abs(offset.z) > depthTolerance || dot(offset.xy, offset.xy) > radius * radius)
				continue;
			float2 local = Local(offset.xy, rig.rotation.xy);
			float curveSlope = 0;
			if (rig.rotation.z != 0) {
				const float bend = sqrt(curveRadius * curveRadius - local.x * local.x);
				local.y += curveRadius - bend - curveRise;
				curveSlope = local.x / bend;
			}
			const float2 uv = local / stripSize + stripOrigin;
			const float2 edge = min(uv, 1 - uv);
			if (any(edge <= 0))
				continue;

			// Each patch rises quickly in place and settles more slowly. Cell boundaries sit in the
			// flat gaps between patches, even at maximum sway, so changing pulse clocks cannot split a peak.
			const float2 anchor = local * frequency + world.yx * drift;
			const float2 cell = floor((anchor + Math::HALF_PI) / Math::TAU);
			const float seed = dot(cell, stagger);
			const float clock = frac(time * lerp(rates.x, rates.y, frac(seed)) + dot(cell, stagger.yx));
			const float pulse = smoothstep(0, pulseTimes.x, clock) * (1 - smoothstep(pulseTimes.x, pulseTimes.y, clock));
			if (pulse == 0)
				continue;
			const float2 margin = smoothstep(0, edgeFade, edge);
			const float2 phase = anchor + sway * sin((clock + float2(seed, -seed)) * Math::TAU);
			const float2 peaks = smoothstep(riseRange.x, riseRange.y, sin(phase));
			const float2 profile = margin * peaks;
			const float height = pulse * rig.baseScale.w * profile.x * profile.y;
			if (height <= lift)
				continue;
			lift = height;

			// Differentiate the dominant rise so even large original water triangles shade smoothly.
			const float span = riseRange.y - riseRange.x;
			const float2 dPeak = RampSlope((sin(phase) - riseRange.x) / span) * cos(phase) / span;
			const float2 dMargin = RampSlope(edge / edgeFade) * sign(0.5 - uv) / (stripSize * edgeFade);
			const float2 dLocal = profile.yx * (peaks * dMargin + margin * dPeak * frequency);
			const float2 dDrift = profile.yx * margin * dPeak * drift;
			const float2 tangent = rig.rotation.xy;
			const float2 normal = float2(-tangent.y, tangent.x) + tangent * curveSlope;
			gradient = pulse * (dLocal.x * tangent + dLocal.y * normal + rig.baseScale.w * dDrift.yx);
		}
		const float fade = 1 - smoothstep(visibleRange.x, visibleRange.y, distance);
		const float fadeSpan = visibleRange.y - visibleRange.x;
		const float dFade = -RampSlope((distance - visibleRange.x) / fadeSpan).x / fadeSpan;
		gradient = crest * Strength() * (gradient * fade + lift * dFade * delta / max(distance, EPSILON_DIVISION));
		return crest * lift * fade * Strength();
	}

	float Lift(float3 world, float time)
	{
		float2 ignored;
		return Lift(world, time, ignored);
	}
}
#endif
#endif
