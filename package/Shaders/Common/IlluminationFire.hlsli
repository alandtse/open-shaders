#ifndef ILLUMINATION_FIRE_HLSLI
#define ILLUMINATION_FIRE_HLSLI

#include "Common/Math.hlsli"
#include "Common/ValueNoise.hlsli"

namespace IlluminationFire
{
	float Height(float z, float centerZ, float radius)
	{
		return saturate(0.5f + (z - centerZ) / max(2.0f * radius, EPSILON_DIVISION));
	}

	/** @brief Bend the upper plume in world space, leaving the fuel bed and atlas coordinates fixed. */
	float3 Displacement(float3 position, float centerZ, float radius, float time, float2 wind, float rain, bool candle)
	{
		const float maxBendRadius = candle ? 3.0f : 36.0f;
		const float extent = min(radius, maxBendRadius);
		const float height = Height(position.z, centerZ, radius);
		const float3 swayFrequency = float3(0.031f, 0.047f, 0.068f);
		const float phase = dot(position, swayFrequency);
		const float2 sway = sin(float2(phase, -phase) + time * float2(5.3f, 6.7f));
		const float2 lean = (candle ? 0.24f : 0.68f) * wind + (candle ? 0.06f : 0.14f) * sway;
		const float quench = candle ? 0.16f : 0.60f;
		const float lift = 0.10f * sin(phase + 8.3f * time) - quench * rain;
		return float3(lean, lift) * (extent * height * height);
	}

#if !defined(VSHADER)
	float3 Roll(float3 p)
	{
		float3 s, c;
		sincos(p, s, c);
		return s.zxy + c.yzx;
	}

	/** @brief Approximate the red edge, gold reaction zone and hot core in the effect's authored gamma space. */
	float3 FireColor(float heat)
	{
		const float3 ember = float3(0.97f, 0.065f, 0.018f);
		const float3 flame = float3(1.0f, 0.385f, 0.044f);
		const float3 core = float3(1.0f, 0.86f, 0.36f);
		return lerp(lerp(ember, flame, smoothstep(0.12f, 0.62f, heat)), core, smoothstep(0.59f, 1.0f, heat));
	}

	float Opacity(float heat, float thickness)
	{
		const float density = smoothstep(0.12f, 0.52f, heat);
		return 1.0f - exp2(-thickness * density);
	}

	static const float kOpticalDepth = 5.0f;

	/** @brief Integrate an advected, folded reaction front through the authored flame layer. */
	float4 Integrate(float3 position, float3 viewDirection, float time, float2 wind, bool candle, float heat, float detail, float height)
	{
		static const int kSamples = 3;
		const float riseRate = candle ? 1.15f : 2.45f;
		const float3 velocity = float3(0.12f, -0.19f, riseRate);
		const float3 p = position - velocity * time;
		const float3 eddy = ValueNoise::Evaluate3(p) - 0.5f;
		const float3 flow = p + eddy * float3(0.77f, 0.77f, 0.58f);
		const float3 shear = float3(wind * eddy.z, 0.0f);
		const float3 axis = float3(4.5f, 4.5f, 2.7f);
		const float3 front = axis * (flow - shear);
		const float3 drift = float3(0.9f, -1.3f, 0.65f) * time;
		const float turbulence = detail * (candle ? 0.32f : 1.0f);
		const float thickness = lerp(0.18f, 0.055f, height);
		const float3 stepRay = axis * viewDirection * thickness;
		float transmission = 1.0f;
		float3 emission = 0.0f;
		[unroll] for (int i = 0; i < kSamples; ++i)
		{
			const float3 q = front + (i - kSamples / 2) * stepRay;
			const float3 roll = Roll(q + drift);
			const float3 fold = Roll(3.21f * q + 2.2f * roll - drift);
			const float fringe = sin(dot(fold, float3(2.4f, -3.2f, 1.7f)) + 2.8f * roll.x);
			const float sheet = 0.21f * (roll.x + roll.y) + 0.20f * (fold.x - fold.z) + 0.53f * eddy.y + 0.09f * detail * fringe;
			const float temperature = saturate(heat + turbulence * sheet);
			const float opacity = Opacity(temperature, kOpticalDepth / kSamples);
			emission += transmission * opacity * FireColor(lerp(heat, temperature, 0.64f));
			transmission *= 1.0f - opacity;
		}
		return float4(emission, 1.0f - transmission);
	}

	/** @brief Retain the source's emission scale, animation and depth fade in straight-alpha space. */
	void Apply(inout float3 color, inout float alpha, float3 worldPosition, float3 viewDirection,
		float time, float2 wind, float rain, bool candle, float height)
	{
		const float scale = candle ? 1.7f : 14.0f;
		const float footprint = max(length(ddx(worldPosition)), length(ddy(worldPosition))) / scale;
		const float detail = 1.0f - smoothstep(0.025f, 0.16f, footprint);
		const float peak = max(color.r, max(color.g, color.b));
		[branch] if (alpha <= 0.0f || peak <= EPSILON_DIVISION || color.b > color.r) return;

		const float fuel = saturate(0.42f * color.g / peak + 0.38f * saturate(peak * alpha));
		const float cooling = rain * (candle ? 0.08f : 0.18f);
		const float heat = saturate(0.32f + fuel - 0.51f * height - cooling);
		float4 layer;
		[branch] if (detail > 0.0f)
			layer = Integrate(worldPosition / scale, viewDirection, time, wind, candle, heat, detail, height);
		else
		{
			const float opacity = Opacity(heat, kOpticalDepth);
			layer = float4(FireColor(heat) * opacity, opacity);
		}
		const float response = candle ? 0.46f : 0.92f;
		const float coverage = lerp(1.0f, layer.a, response);
		color = lerp(color, layer.rgb * peak, response) / coverage;
		alpha = saturate(alpha * coverage);
	}
#endif
}
#endif
