Texture2D<float4> WaterCaustics : register(t65);

namespace WaterEffects
{
	static const float CausticsUVScale = 0.005;
	static const float CausticsDispersionScale = 0.025;

	float2 PanCausticsUV(float2 uv, float speed, float tiling)
	{
		return frac(mad(uv, tiling, float2(SharedData::Timer * speed * SharedData::csUtilitySettings.waterCausticsSpeed, 0.0)));
	}

	float SampleCaustics(float2 uv, float2 uvDdx, float2 uvDdy)
	{
		return WaterCaustics.SampleGrad(SampColorSampler, uv, uvDdx, uvDdy).x;
	}

	// Approximate wavelength-dependent refraction by offsetting red/blue around green.
	float3 SampleCausticsDispersion(float2 uv, float2 dispersionOffset, float2 uvDdx, float2 uvDdy, float2 dispersionDdx, float2 dispersionDdy)
	{
		float center = SampleCaustics(uv, uvDdx, uvDdy);
		float2 dispersed = float2(
			SampleCaustics(mad(dispersionOffset, -0.75, uv), mad(dispersionDdx, -0.75, uvDdx), mad(dispersionDdy, -0.75, uvDdy)),
			SampleCaustics(uv + dispersionOffset, uvDdx + dispersionDdx, uvDdy + dispersionDdy));
		return float3(center + dispersed, center * 2.0).xzy * 0.5;
	}

	/** @brief One caustics layer, or 1 at zero weight. Keep the branch: ?: would run its six texture reads every time. */
	float3 SampleCausticsLayer(float weight, float2 uv1, float2 uv2, float2 dispersionOffset, float2 uvDdx, float2 uvDdy, float2 dispersionDdx, float2 dispersionDdy)
	{
		float3 layer = 1.0.xxx;
		[branch] if (weight > 0.0)
		{
			layer = min(SampleCausticsDispersion(uv1, dispersionOffset, uvDdx, uvDdy, dispersionDdx, dispersionDdy), SampleCausticsDispersion(uv2, dispersionOffset, uvDdx * -0.5, uvDdy * -0.5, dispersionDdx, dispersionDdy)) * 4.0;
		}
		return layer;
	}

	float3 ComputeCaustics(float4 waterData, float3 worldPosition, uint eyeIndex)
	{
		float3 result = 1.0.xxx;
		float causticsDistToWater = waterData.w - worldPosition.z;
		float shoreFactorCaustics = saturate(causticsDistToWater / 64.0);

		// Gradients come from the unwrapped UV and are taken outside the branch: PanCausticsUV's frac() would put a
		// mip seam at every wrap, and screen derivatives are undefined in divergent control flow.
		float2 causticsUV = (worldPosition.xy + SharedData::GetWorldEyePosition(eyeIndex).xy) * (CausticsUVScale * SharedData::csUtilitySettings.waterCausticsTiling);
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

			float2 causticsUV1 = PanCausticsUV(causticsUV, 0.5 * 0.2, 1.0);
			float2 causticsUV2 = PanCausticsUV(causticsUV, 1.0 * 0.2, -0.5);

			const float3 causticsHigh = SampleCausticsLayer(causticsFade, causticsUV1, causticsUV2, dispersionOffset, causticsUVDdx, causticsUVDdy, dispersionDdx, dispersionDdy);

			causticsUV *= 0.5;
			dispersionOffset *= 0.5;
			causticsUVDdx *= 0.5;
			causticsUVDdy *= 0.5;
			dispersionDdx *= 0.5;
			dispersionDdy *= 0.5;

			causticsUV1 = PanCausticsUV(causticsUV, 0.5 * 0.1, 1.0);
			causticsUV2 = PanCausticsUV(causticsUV, 1.0 * 0.1, -0.5);

			const float3 causticsLow = SampleCausticsLayer(1.0 - causticsFade, causticsUV1, causticsUV2, dispersionOffset, causticsUVDdx, causticsUVDdy, dispersionDdx, dispersionDdy);

			const float3 caustics = lerp(causticsLow, causticsHigh, causticsFade);
			result = max(0.0, lerp(1.0.xxx, caustics, shoreFactorCaustics * SharedData::csUtilitySettings.waterCausticsStrength));
		}

		return result;
	}
}
