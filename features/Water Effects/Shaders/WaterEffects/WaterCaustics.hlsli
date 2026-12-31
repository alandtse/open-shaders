#if defined(RAYTRACED_ILLUMINATION)
#	include "Common/NativeWaterWaves.hlsli"
#endif

Texture2D<float4> WaterCaustics : register(t65);

namespace WaterEffects
{
	static const float CausticsUVScale = 0.005;
	static const float CausticsDispersionScale = 0.025;

#if defined(RAYTRACED_ILLUMINATION)
	void RefractCaustics(float2 worldXY, float uvScale, float depthFade, inout float2 uv, inout float2 uvDdx, inout float2 uvDdy)
	{
		const float projectionDistance = 132.0;
		const float time = SharedData::Timer * SharedData::csUtilitySettings.waterCausticsSpeed;
		float2 height, slope;
		sincos(NativeSwellPhase(worldXY, time), height, slope);
		const float2 displacement = projectionDistance * depthFade * SharedData::csUtilitySettings.waterWaveAmplitude * NATIVE_WAVE_STEEPNESS.xy;
		uv -= mul(slope * displacement, NativeSwellAxes) * uvScale;

		// Differentiate the swell analytically so the dry side of a quad can skip refraction.
		const float2 curvature = height * displacement * NativeWaveFrequency.xy;
		uvDdx += mul(mul(NativeSwellAxes, uvDdx) * curvature, NativeSwellAxes);
		uvDdy += mul(mul(NativeSwellAxes, uvDdy) * curvature, NativeSwellAxes);
	}
#endif

	float2 PanCausticsUV(float2 uv, float speed, float tiling)
	{
		return frac((float2(1, 0) * SharedData::Timer * speed * SharedData::csUtilitySettings.waterCausticsSpeed) + (uv * tiling));
	}

	float SampleCaustics(float2 uv, float2 uvDdx, float2 uvDdy)
	{
		return WaterCaustics.SampleGrad(SampColorSampler, uv, uvDdx, uvDdy).x;
	}

	// Approximate wavelength-dependent refraction by offsetting red/blue around green.
	float3 SampleCausticsDispersion(float2 uv, float2 dispersionOffset, float2 uvDdx, float2 uvDdy, float2 dispersionDdx, float2 dispersionDdy)
	{
		float center = SampleCaustics(uv, uvDdx, uvDdy);
		float3 dispersed = float3(
			SampleCaustics(uv - dispersionOffset * 0.75, uvDdx - dispersionDdx * 0.75, uvDdy - dispersionDdy * 0.75),
			center,
			SampleCaustics(uv + dispersionOffset, uvDdx + dispersionDdx, uvDdy + dispersionDdy));
		return lerp(center.xxx, dispersed, 0.5);
	}

	float3 ComputeCaustics(float4 waterData, float3 worldPosition, uint eyeIndex)
	{
		float3 result = 1.0.xxx;
		float causticsDistToWater = waterData.w - worldPosition.z;
		float shoreFactorCaustics = saturate(causticsDistToWater / 64.0);

		// Gradients come from the unwrapped UV and are taken outside the branch: PanCausticsUV's frac() would put a
		// mip seam at every wrap, and screen derivatives are undefined in divergent control flow.
		const float2 worldXY = worldPosition.xy + SharedData::GetWorldEyePosition(eyeIndex).xy;
		const float uvScale = CausticsUVScale * SharedData::csUtilitySettings.waterCausticsTiling;
		float2 causticsUV = worldXY * uvScale;
		float dispersionAmount = CausticsDispersionScale * shoreFactorCaustics * saturate(causticsDistToWater / 256.0) * SharedData::csUtilitySettings.waterCausticsDispersion;
		float2 dispersionOffset = float2(0.6, 0.8) * dispersionAmount;
		const float mipScale = exp2(SharedData::MipBias);
		float2 causticsUVDdx = ddx(causticsUV) * mipScale;
		float2 causticsUVDdy = ddy(causticsUV) * mipScale;
		float2 dispersionDdx = float2(0.6, 0.8) * ddx(dispersionAmount) * mipScale;
		float2 dispersionDdy = float2(0.6, 0.8) * ddy(dispersionAmount) * mipScale;

		if (shoreFactorCaustics > 0.0 && SharedData::csUtilitySettings.waterCausticsStrength > 0.0) {
			float causticsFade = 1.0 - saturate(causticsDistToWater / 1024.0);
			causticsFade *= causticsFade;

#if defined(RAYTRACED_ILLUMINATION)
			const float2 focusFootprint = float2(0.01, 0.05);
			const float shallowsGain = 2.0;
			const float footprint = max(length(causticsUVDdx), length(causticsUVDdy));
			const float resolved = 1 - smoothstep(focusFootprint.x * mipScale, focusFootprint.y * mipScale, footprint);
			const float focus = causticsFade * resolved;
			shoreFactorCaustics = saturate(shoreFactorCaustics * lerp(1, shallowsGain, resolved));
			RefractCaustics(worldXY, uvScale, causticsFade, causticsUV, causticsUVDdx, causticsUVDdy);
#endif

			float2 causticsUV1 = PanCausticsUV(causticsUV, 0.5 * 0.2, 1.0);
			float2 causticsUV2 = PanCausticsUV(causticsUV, 1.0 * 0.2, -0.5);

			const float3 causticsHigh =
				(causticsFade > 0.0) ? (min(SampleCausticsDispersion(causticsUV1, dispersionOffset, causticsUVDdx, causticsUVDdy, dispersionDdx, dispersionDdy), SampleCausticsDispersion(causticsUV2, dispersionOffset, causticsUVDdx * -0.5, causticsUVDdy * -0.5, dispersionDdx, dispersionDdy)) * 4.0) : 1.0.xxx;

			causticsUV *= 0.5;
			dispersionOffset *= 0.5;
			causticsUVDdx *= 0.5;
			causticsUVDdy *= 0.5;
			dispersionDdx *= 0.5;
			dispersionDdy *= 0.5;

			causticsUV1 = PanCausticsUV(causticsUV, 0.5 * 0.1, 1.0);
			causticsUV2 = PanCausticsUV(causticsUV, 1.0 * 0.1, -0.5);

			const float3 causticsLow =
				(causticsFade < 1.0) ? (min(SampleCausticsDispersion(causticsUV1, dispersionOffset, causticsUVDdx, causticsUVDdy, dispersionDdx, dispersionDdy), SampleCausticsDispersion(causticsUV2, dispersionOffset, causticsUVDdx * -0.5, causticsUVDdy * -0.5, dispersionDdx, dispersionDdy)) * 4.0) : 1.0.xxx;

			float3 caustics = lerp(causticsLow, causticsHigh, causticsFade);
#if defined(RAYTRACED_ILLUMINATION)
			const float2 ridgeRange = float2(0.48, 1.18);
			const float lightGain = 1.28;
			const float ridgeGain = 0.95;
			const float peakLight = 3.4;
			const float3 ridges = smoothstep(ridgeRange.x, ridgeRange.y, caustics);
			const float3 focused = min(peakLight, caustics * lightGain + ridges * ridgeGain);
			caustics = lerp(caustics, focused, focus);
#endif
			result = max(0.0, lerp(1.0.xxx, caustics, shoreFactorCaustics * SharedData::csUtilitySettings.waterCausticsStrength));
		}

		return result;
	}
}
