#ifndef ILLUMINATION_FIRE_HLSLI
#define ILLUMINATION_FIRE_HLSLI

#include "Common/IlluminationFirePulse.hlsli"
#include "Common/Math.hlsli"

namespace IlluminationFire
{
	static const float kTop = 1.10f;
	static const float kBottom = -0.07f;

	float Radius(bool candle)
	{
		return candle ? 0.21f : 0.47f;
	}

	float2 Lean(float2 wind, bool candle)
	{
		const float drift = candle ? 0.16f : 0.42f;
		return drift * wind;
	}

#if !defined(VSHADER)
	float3 Roll(float3 p)
	{
		float3 s, c;
		sincos(p, s, c);
		return s.zxy + c.yzx;
	}

	float3 FireColor(float heat)
	{
		const float3 ember = float3(0.94f, 0.065f, 0.018f);
		const float3 flame = float3(1.31f, 0.46f, 0.047f);
		const float3 core = float3(1.53f, 1.29f, 0.56f);
		const float2 edgeHeat = float2(0.08f, 0.52f);
		const float2 coreHeat = float2(0.47f, 0.98f);
		return lerp(lerp(ember, flame, smoothstep(edgeHeat.x, edgeHeat.y, heat)), core, smoothstep(coreHeat.x, coreHeat.y, heat));
	}

	float Temperature(float3 p, float time, bool candle)
	{
		const float3 frequency = float3(13.0f, 13.0f, 7.5f);
		const float3 speed = float3(0.76f, -1.08f, -6.4f);
		const float3 spin = float3(-0.74f, 1.25f, 0.45f);
		const float3 q = p * frequency + time * speed;
		const float3 flow = Roll(q + spin * time);
		const float z = saturate(p.z);
		const float ignitionHeight = 0.09f;
		const float tipHeight = 0.76f;
		const float fuel = smoothstep(kBottom, ignitionHeight, p.z);
		const float taper = 1.0f - smoothstep(tipHeight, kTop, z);
		float heat;
		if (candle) {
			const float2 wickBend = float2(0.008f, 0.037f);
			const float2 wickRadius = float2(0.095f, 0.047f);
			const float wickHeat = 1.42f, wickCooling = 0.23f;
			const float2 wick = p.xy + flow.xy * (wickBend.x + wickBend.y * z);
			const float width = wickRadius.x + wickRadius.y * fuel;
			heat = saturate(wickHeat - length(wick) / width - z - wickCooling * z * z);
		} else {
			const float2 foldScale = float2(2.48f, 1.86f);
			const float3 fringeScale = float3(4.93f, 2.26f, 1.31f);
			const float4 displacement = float4(0.023f, 0.073f, 0.037f, 0.009f);
			const float3 fuelProfile = float3(1.31f, 1.27f, 3.48f);
			const float3 turbulence = float3(0.19f, 0.18f, 0.115f);
			const float edgeStart = 0.34f;
			const float3 fold = Roll(foldScale.x * q + foldScale.y * flow - spin * time);
			const float3 fringe = Roll(fringeScale.x * q.zxy + fringeScale.y * fold + fringeScale.z * flow);
			const float2 warped = p.xy + (displacement.x + displacement.y * z) * flow.xy + displacement.z * fold.yz + displacement.w * fringe.zx;
			const float burn = fuelProfile.x - fuelProfile.y * z - fuelProfile.z * length(warped);
			const float sheet = turbulence.x * flow.z + turbulence.y * (fold.x - fold.z) + turbulence.z * fringe.y;
			const float envelope = 1.0f - smoothstep(edgeStart, Radius(false), length(p.xy));
			heat = saturate(burn + sheet) * envelope;
		}
		return heat * fuel * taper;
	}

	float4 Integrate(float3 eye, float3 direction, float first, float last, float time, float cooling, bool candle)
	{
		const float radius = Radius(candle);
		const float maxSteps = candle ? 20.0f : 56.0f;
		const float minSteps = 8.0f;
		const float2 detailRange = float2(2.0f, 18.0f);
		const float2 densityRange = float2(0.09f, 0.43f);
		const float detail = 1.0f - smoothstep(detailRange.x, detailRange.y, first);
		const float stride = max(last - first, 2.0f * radius) / lerp(minSteps, maxSteps, detail);
		const float span = (last - first) / stride;
		const int steps = (int)ceil(span);
		const float3 start = eye + first * direction;
		const float extinction = (candle ? 21.0f : 10.5f) * stride;
		const float cutoff = 0.012f;
		float transmission = 1.0f;
		float3 emission = 0.0f;
		[loop] for (int i = 0; i < steps && transmission > cutoff; ++i)
		{
			const float weight = saturate(span - i);
			const float heat = Temperature(start + ((i + 0.5f * weight) * stride) * direction, time, candle);
			const float density = smoothstep(densityRange.x, densityRange.y, heat);
			const float opacity = 1.0f - exp2(-extinction * density * weight);
			emission += transmission * opacity * FireColor(heat);
			transmission *= 1.0f - opacity;
		}
		return float4(emission * (1.0f - cooling), 1.0f - transmission);
	}

	/** @brief Integrate emission over the portion of a sheared world volume visible before the closest opaque hit. */
	float4 Trace(float3 origin, float3 direction, float farDistance, float3 base, float height, float time, float2 wind, float rain, bool candle)
	{
		const float radius = Radius(candle);
		const float2 lean = Lean(wind, candle);
		const float3 lower = float3(-radius, -radius, kBottom);
		const float3 upper = float3(radius, radius, kTop);
		const float quench = candle ? 0.12f : 0.36f;
		const float3 stretch = float3(1.0f, 1.0f, rcp(1.0f - quench * rain));
		float3 eye = (origin - base) / max(height, EPSILON_DIVISION);
		eye.xy -= eye.z * lean;
		direction.xy -= direction.z * lean;
		eye *= stretch;
		direction *= stretch;
		const float3 inv = (direction >= 0.0f ? 1.0f : -1.0f) / max(abs(direction), EPSILON_DIVISION);
		const float3 a = (lower - eye) * inv;
		const float3 b = (upper - eye) * inv;
		const float3 nearT = min(a, b);
		const float3 farT = max(a, b);
		const float first = max(0.0f, max(nearT.x, max(nearT.y, nearT.z)));
		const float last = min(farDistance / max(height, EPSILON_DIVISION), min(farT.x, min(farT.y, farT.z)));
		const float phase = FirePulse::Phase(base);
		const float riseRate = candle ? 1.35f : 1.85f;
		float4 fire = 0.0f;
		[branch] if (last > first)
		{
			fire = Integrate(eye, direction, first, last, time * riseRate + phase, quench * rain, candle);
			fire.rgb *= sqrt(FirePulse::Gain(time, phase, candle));
		}
		return fire;
	}
#endif
}
#endif
