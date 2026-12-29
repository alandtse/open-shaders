#ifndef NATIVE_SHORE_WAVE_HLSLI
#define NATIVE_SHORE_WAVE_HLSLI

#include "Common/IlluminationMaterialFlags.hlsli"
#include "Common/Math.hlsli"

namespace NativeShoreWave
{
	static const float2 stripSize = float2(4400, 1600);
	static const float2 stripOrigin = float2(0.5, 0.25);
	static const float curveRise = 250;
	static const float curveRadius = 2700;
	static const float waveCount = 3.2;
	static const float crestHeight = 88;
	static const float leadingCrest = 0.81;
	static const float2 swellBend = float2(0.058, 0.024);
	static const float2 bendFrequency = float2(13, 31);
	static const float2 bendAcross = float2(2.7, -5.3);

#if defined(VSHADER)
	struct Strip
	{
		float2 uv;
		float2 direction;
	};

	Strip GetStrip(float2 model, bool curved)
	{
		Strip strip;
		strip.direction = float2(0, 1);
		if (curved) {
			const float arc = sqrt(max(0, curveRadius * curveRadius - model.x * model.x));
			model.y += curveRadius - arc - curveRise;
			strip.direction = float2(model.x, arc) / curveRadius;
		}
		strip.uv = model / stripSize + stripOrigin;
		return strip;
	}
#endif

	float Phase(float2 uv)
	{
		const float2 bend = sin(uv.x * bendFrequency + uv.y * bendAcross);
		return (uv.y - leadingCrest + dot(bend, swellBend)) * waveCount;
	}

	float Envelope(float2 uv)
	{
		const float2 fade = float2(0.12, 0.16);
		const float2 margin = smoothstep(0, fade, min(uv, 1 - uv));
		return margin.x * margin.y;
	}

	float Ridge(float phase)
	{
		const float back = 0.23;
		const float face = 0.12;
		const float tailStart = 0.38;
		const float d = frac(phase + 0.5) - 0.5;
		const float distance = d / (d < 0 ? back : face);
		return exp2(-distance * distance) * (1 - smoothstep(tailStart, 0.5, abs(d)));
	}

#if defined(VSHADER)
	float2 Roll(inout float3 position, float plane, float scale, Strip strip, float3x4 worldMatrix)
	{
		const float liftRange = 128;
		const float runup = 0.14;
		const float baseLift = 1.5;
		const float crestLean = 0.34;
		const float orbitRadius = 0.25;
		const float lift = saturate((position.z - plane) / (scale * liftRange));
		const float coverage = Envelope(strip.uv);
		float2 uv = strip.uv;
		uv.y -= (lift - 0.5) * runup * coverage;
		const float phase = Phase(uv);
		const float ridge = Ridge(phase);
		const float2 direction = mul((float2x2)worldMatrix, strip.direction);
		const float2 shoreward = direction * rsqrt(max(dot(direction, direction), EPSILON_LENGTH_SQ_DEGENERATE));
		const float surge = crestLean * lift * ridge - orbitRadius * sin(Math::TAU * phase);
		position.xy += shoreward * (scale * coverage * crestHeight * surge);
		position.z = plane + scale * coverage * (baseLift + crestHeight * ridge);
		return uv;
	}
#else
	static const float minimumAlpha = 1.0 / 255.0;
	static const float gloss = 0.12;
	static const float shininess = 36;

	struct Profile
	{
		float phase;
		float coverage;
		float ridge;
	};

	Profile Evaluate(float2 uv, float2 worldXY, float time)
	{
		const float2 rippleFrequency = float2(79, 133);
		const float2 rippleSpeed = float2(-1.25, 0.83);
		const float2 rippleStrength = float2(0.013, 0.007);
		const float3 causticRates = float3(0.035, -0.024, 1.45);
		const float distortion = 0.009;
		Profile wave;
		wave.coverage = Envelope(uv);
		wave.phase = Phase(uv) + dot(sin(uv.x * rippleFrequency + time * rippleSpeed), rippleStrength);
		wave.phase += distortion * sin(dot(float3(worldXY, time), causticRates));
		wave.ridge = Ridge(wave.phase);
		return wave;
	}

	float4 Surface(Profile wave, float3 viewDir)
	{
		const float3 troughTint = float3(0.48, 0.51, 0.54);
		const float3 crestTint = float3(0.95, 0.965, 0.98);
		const float3 glancingTint = float3(0.91, 0.925, 0.94);
		const float2 opacity = float2(0.025, 0.81);
		const float grazing = pow(1 - saturate(abs(viewDir.z)), 5);
		const float3 tint = lerp(lerp(troughTint, crestTint, wave.ridge), glancingTint, grazing);
		const float visibility = lerp(opacity.x, opacity.y, wave.ridge * wave.ridge) + grazing * opacity.x;
		return float4(tint, visibility * wave.coverage);
	}

	static const float3 foamTint = float3(0.99, 0.995, 1.0);
	static const float2 veinRate = float2(407, 727);
	static const float2 eddyShear = float2(49, 32);

	float Chop(float2 worldXY, float time)
	{
		const float2 washFrequency = float2(0.058, 0.024);
		const float washSpeed = 2.2;
		return sin(dot(worldXY, washFrequency) + washSpeed * time);
	}

	float Breaking(float along, float phase, float chop, float time)
	{
		const float2 breakerRates = float2(37, 71);
		const float2 breakerDrift = float2(-1.12, 1.52);
		const float2 foamRange = float2(-0.68, 0.48);
		const float veinContrast = 0.32;
		const float breaker = dot(sin(breakerRates * along + breakerDrift * time + phase), 0.5.xx);
		return smoothstep(foamRange.x, foamRange.y, breaker + veinContrast * chop);
	}

	float Veins(float along, float d, float chop, float time)
	{
		const float2 veinDrift = float2(1.48, -1.86);
		const float2 shear = float2(28, -23);
		const float2 veinWeights = float2(0.56, 0.44);
		const float2 eddyRate = float2(153, -221);
		const float2 eddyDrift = float2(-0.83, 1.19);
		const float2 eddyStrength = float2(0.92, 1.45);
		const float2 eddy = sin(along * eddyRate + time * eddyDrift + d * eddyShear + chop);
		const float2 strands = sin(veinRate * along + time * veinDrift + d * shear + eddy * eddyStrength);
		return dot(strands, veinWeights);
	}

	float LaceVisibility(float alongWidth, float phaseWidth)
	{
		const float2 detailLimit = float2(0.45, 1.35);
		const float footprint = max(alongWidth * veinRate.y, phaseWidth * eddyShear.x);
		return 1 - smoothstep(detailLimit.x, detailLimit.y, footprint);
	}

	float4 Foam(Profile wave, float2 uv, float2 worldXY, float3 viewDir, float time)
	{
		const float2 veinWidth = float2(0.06, 0.28);
		const float2 washLength = float2(0.05, 0.29);
		const float2 lineWidth = float2(0.016, 0.049);
		const float2 crestOpacity = float2(0.82, 0.98);
		const float foamSheet = 0.32;
		const float phase = wave.phase;
		const float d = frac(phase + 0.5) - 0.5;
		const float aa = fwidth(phase);
		const float chop = Chop(worldXY, time);
		const float breaking = Breaking(uv.x, phase, chop, time);
		const float ribbon = 1 - smoothstep(lineWidth.x, lineWidth.y + aa, abs(d));
		const float veins = Veins(uv.x, d, chop, time);
		const float width = veinWidth.y + 0.5 * fwidth(veins);
		const float lace = (1 - smoothstep(veinWidth.x, width, abs(veins))) * veinWidth.y / width;
		const float resolved = LaceVisibility(fwidth(uv.x), aa);
		const float wash = (1 - smoothstep(washLength.x, washLength.y, abs(d))) * smoothstep(-washLength.x, 0, d);
		const float whitewater = wash * lerp(foamSheet * breaking, 1, lace * resolved);
		const float rim = ribbon * lineWidth.y / (lineWidth.y + aa);
		const float visibility = lerp(crestOpacity.x, crestOpacity.y, saturate(abs(viewDir.z)));
		return float4(foamTint, wave.coverage * breaking * visibility * saturate(rim + whitewater));
	}

#	if defined(NATIVE_SHORE_WASH)
	struct Wash
	{
		float exposed;
		float foam;
	};

	Wash GetWash(float3 bed, float2 eyeXY, float relativeDepth, float time)
	{
		const float2 bankFacing = float2(0.45, 0.8);
		const float2 bankSlope = float2(0.025, 0.09);
		const float2 depthFade = float2(1.42, 1.9);
		const float2 resolutionFade = float2(0.06, 0.24);
		const float2 contactFade = float2(0.0, 0.055);
		const float2 frontRange = float2(0.04, 1.28);
		const float2 alongShore = float2(0.8, -0.6);
		const float2 swellFrequency = float2(0.009, 0.016);
		const float alongDrift = 0.004;
		const float swellPeriod = 3.75;
		const float bend = 0.85;
		const float chopDepth = 0.062;
		const float2 filmEdge = float2(-0.15, 0.06);
		const float2 laceWidth = float2(0.055, 0.26);
		const float2 foamStrength = float2(0.32, 0.98);
		const float2 crestStrength = float2(0.34, 0.96);
		const float laceStrength = 0.8;

		Wash wash = (Wash)0;
		// Sample gradients across the full quad so depth discontinuities fade out at silhouettes.
		const float3 bedX = ddx(bed);
		const float3 bedY = ddy(bed);
		const float footprint = fwidth(relativeDepth);
		[branch] if (relativeDepth > 0 && relativeDepth < depthFade.y && footprint < resolutionFade.y)
		{
			const float3 face = cross(bedX, bedY);
			const float3 bank = face * rsqrt(max(dot(face, face), EPSILON_LENGTH_SQ_DEGENERATE));
			const float slope = smoothstep(bankSlope.x, bankSlope.y, length(bank.xy)) * smoothstep(bankFacing.x, bankFacing.y, abs(bank.z));
			const float resolved = 1 - smoothstep(resolutionFade.x, resolutionFade.y, footprint);
			const float coverage = slope * resolved * (1 - smoothstep(depthFade.x, depthFade.y, relativeDepth));
			const float2 xy = bed.xy + eyeXY;
			const float along = dot(xy, alongShore);
			const float chop = Chop(xy, time);
			const float cycle = Math::TAU * time / swellPeriod + alongDrift * along + bend * sin(dot(xy, swellFrequency));
			const float front = lerp(frontRange.x, frontRange.y, 0.5 + 0.5 * cos(cycle)) + chopDepth * chop;
			const float d = relativeDepth - front;
			const float sheet = smoothstep(filmEdge.x, filmEdge.y, d);
			const float stripU = along / stripSize.x;
			const float breaking = Breaking(stripU, d, chop, time);
			const float alongWidth = abs(dot(bedX.xy, alongShore)) + abs(dot(bedY.xy, alongShore));
			const float detail = LaceVisibility(alongWidth / stripSize.x, footprint);
			const float lace = 1 - smoothstep(laceWidth.x, laceWidth.y, abs(Veins(stripU, d, chop, time)));
			const float crest = lerp(crestStrength.x, crestStrength.y, 0.5 + 0.5 * sin(cycle));
			const float strength = lerp(foamStrength.x, foamStrength.y, breaking);
			wash.exposed = coverage * (1 - sheet);
			wash.foam = coverage * smoothstep(contactFade.x, contactFade.y, relativeDepth) * strength *
			            Ridge(-clamp(d, -0.5, 0.5)) * saturate(crest + sheet * laceStrength * lace * detail);
		}
		return wash;
	}
#	endif

	float4 Composite(float4 water, float4 foam)
	{
		const float transmitted = water.a * (1 - foam.a);
		const float alpha = foam.a + transmitted;
		return float4((foam.rgb * foam.a + water.rgb * transmitted) / max(alpha, EPSILON_DIVISION), alpha);
	}

	float3 Normal(Profile wave, float2 position, float scale, float3 ripple)
	{
		// Differentiate the smooth crest instead of the coarse triangles of the original rig.
		const float3 p = float3(position, wave.ridge * wave.coverage * crestHeight * scale);
		const float3 face = cross(ddy(p), ddx(p));
		const float2 slope = face.xy * sign(face.z) / max(abs(face.z), EPSILON_DIVISION);
		return normalize(float3(ripple.xy + slope, 1));
	}
#endif
}
#endif
