// Turns cascade 0 into per-pixel irradiance and AO on the half-resolution grid, then blends with
// last frame's result (reprojected) so the per-frame probe jitter averages out.

#include "RadianceCascades/Common.hlsli"

Texture2D<float4> DepthNormal : register(t0);
Texture2D<float4> Cascade0 : register(t1);
Texture2D<float4> History : register(t2);
Texture2D<float2> MotionVectors : register(t3);  // full resolution, uv units
Texture2D<float4> PrevDepthNormal : register(t4);
Texture2D<float2> DepthSlope : register(t5);     // change of 1 / view z per work pixel, relative (PrepCS)
Texture2D<float3> HistoryStats : register(t13);  // frames accumulated, temporal sigma of luminance and of AO
Texture2D<float4> Cascade0Moment : register(t14);
Texture2D<float4> HistoryMoment : register(t15);
Texture2D<float4> Cascade0Env : register(t16);
Texture2D<float4> HistoryAmbient : register(t18);

RWTexture2D<float4> OutIrradianceAO : register(u0);
RWTexture2D<float3> OutStats : register(u1);
RWTexture2D<float4> OutMoment : register(u2);   // luminance arriving at the pixel: xyz summed by world direction, w total
RWTexture2D<float4> OutAmbient : register(u3);  // rgb: share of the environment's light that reaches the pixel

groupshared float4 gCurrent[8][8];
groupshared uint gValid[8][8];
groupshared float3 gAmbient[8][8];
groupshared float4 gPlane[8][8];

// The bitmask weights hidden elevation uniformly in cos(theta); averaging cos over that gives 1/2,
// so a surface enclosed by uniform radiance L gathers L/2. Doubling returns irradiance / pi,
// the quantity the diffuse composite multiplies by albedo.
static const float kCosineNormalisation = 2.0;

static const float kClampSigma = 2.0;
static const float kHistorySearch = 2.0;   // work pixels around the reprojected position searched for an uncovered pixel's history
static const float kWideConfidence = 0.5;  // trust in history found that way; also the bilinear confidence below which it is searched

// How well last frame's work pixel tap matches this pixel: inside the grid, at its depth (or where
// its world position was last frame) and facing the same way. 0..1. The tolerance includes the depth
// change the surface's slope gives over the distance to the tap, so ground seen at a grazing angle
// keeps its history while the camera moves instead of matching only the nearest tap.
float HistoryMatch(int2 tap, float viewZ, float stillZ, float3 N, float tolerance)
{
	float match = 0;
	[branch] if (all(tap >= 0) && all(tap < (int2)WorkSize))
	{
		const float4 prevDN = PrevDepthNormal[tap];
		const float change = min(abs(prevDN.x - viewZ), abs(prevDN.x - stillZ));
		match = saturate(1.0 - change / tolerance) * saturate((dot(prevDN.yzw, N) - 0.5) / 0.3);
	}
	return match;
}

float Luminance(float3 colour)
{
	return dot(colour, float3(0.2126, 0.7152, 0.0722));
}

[numthreads(8, 8, 1)] void main(uint3 gid : SV_GroupID, uint3 gtid : SV_GroupThreadID) {
	// Every thread reaches the group barrier below, so out-of-range and sky pixels only skip work.
	const int2 pixel = (int2)(gid.xy * 6 + gtid.xy) - 1;
	const bool inside = all(pixel >= 0) && all(pixel < (int2)WorkSize);
	const float4 dn = inside ? DepthNormal[pixel] : 0;
	const float viewZ = dn.x;
	const float3 N = dn.yzw;
	const bool valid = inside && viewZ > SharedData::CameraData.y && viewZ <= 1e6;
	const float3 P = WorkToViewPosition(pixel + 0.5, viewZ);

	const bool traceAmbient = AmbientAmount > 0;
	float4 current = float4(0, 0, 0, 1);
	float4 moment = 0;
	float3 ambient = 1;
	[branch] if (valid)
	{
		float2 cascadeSize;
		Cascade0.GetDimensions(cascadeSize.x, cascadeSize.y);
		const float2 jitterOffset = (ProbeJitter - 0.5) * ProbeSpacing;
		float2 grid = (pixel + 0.5 - jitterOffset) / ProbeSpacing - 0.5;
		int2 base = (int2)floor(grid);
		float2 f = grid - base;
		int2 probes = (int2)ceil((float2)WorkSize / ProbeSpacing);

		float4 acc = 0;
		float4 plain = 0;
		float4 accMoment = 0;
		float4 plainMoment = 0;
		float4 accEnv = 0;
		float4 plainEnv = 0;
		float wsum = 0;
		[unroll] for (uint k = 0; k < 4; ++k)
		{
			int2 p = clamp(base + int2(k & 1, k >> 1), 0, probes - 1);
			float w = ((k & 1) ? f.x : 1 - f.x) * ((k >> 1) ? f.y : 1 - f.y);
			const float2 probeUV = ((uint2)p * kTile0 + 1) / cascadeSize;
			const float4 sum = Cascade0.SampleLevel(samplerLinearClamp, probeUV, 0);
			const float4 sumMoment = Cascade0Moment.SampleLevel(samplerLinearClamp, probeUV, 0);
			float4 sumEnv = 0;
			[branch] if (traceAmbient)
				sumEnv = Cascade0Env.SampleLevel(samplerLinearClamp, probeUV, 0);
			plain += w * sum;
			plainMoment += w * sumMoment;
			plainEnv += w * sumEnv;

			const uint2 probePixel = (uint2)clamp(ProbeCentre((uint2)p, ProbeSpacing), 0.5, (float2)WorkSize - 0.5);
			const float4 probeDN = DepthNormal[probePixel];
			const float3 probeP = WorkToViewPosition(probePixel + 0.5, probeDN.x);
			const float facing = saturate(dot(probeDN.yzw, N));
			w *= exp(-abs(dot(probeP - P, N)) / max(viewZ * 0.05, 1.0)) * (facing * facing + 0.02);
			acc += w * sum;
			accMoment += w * sumMoment;
			accEnv += w * sumEnv;
			wsum += w;
		}
		accMoment = wsum > 1e-3 ? accMoment / wsum : plainMoment;
		accEnv = wsum > 1e-3 ? accEnv / wsum : plainEnv;
		if (traceAmbient && accEnv.a > 1e-4)
			ambient = saturate(accEnv.rgb / accEnv.a);
		moment = float4(FrameBuffer::ViewToWorld(accMoment.xyz, false), accMoment.w);
		// Thin objects (hanging meat, branches) can have no probe on their own surface; fall back to the
		// plain bilinear blend rather than dividing a near-zero weight into a speckle.
		acc = wsum > 1e-3 ? acc / wsum : plain;

		// Light from beyond the screen-space reach (interior probes, far layer) is already merged in
		// by the top cascade.
		current = float4(acc.rgb * (kCosineNormalisation * Strength), saturate(acc.a));
	}
	gCurrent[gtid.y][gtid.x] = current;
	gValid[gtid.y][gtid.x] = valid ? 1u : 0u;
	gAmbient[gtid.y][gtid.x] = ambient;
	gPlane[gtid.y][gtid.x] = float4(N, dot(N, P));
	GroupMemoryBarrierWithGroupSync();
	if (!inside || any(gtid.xy < 1) || any(gtid.xy > 6))
		return;
	if (!valid) {
		OutIrradianceAO[pixel] = current;
		OutStats[pixel] = 0;
		OutMoment[pixel] = 0;
		OutAmbient[pixel] = 1;
		return;
	}

	float4 sum = 0;
	float4 sumSq = 0;
	float3 ambientSum = 0;
	float3 ambientSumSq = 0;
	float count = 0;
	float3 filtered = 0;
	float filteredWeight = 0;
	const float planeTolerance = max(viewZ * 0.05, 1.0);
	[unroll] for (int dy = -1; dy <= 1; ++dy)
		[unroll] for (int dx = -1; dx <= 1; ++dx)
	{
		int2 g = (int2)gtid.xy + int2(dx, dy);
		if (gValid[g.y][g.x] != 0u) {
			float4 n = gCurrent[g.y][g.x];
			sum += n;
			sumSq += n * n;
			const float3 a = gAmbient[g.y][g.x];
			ambientSum += a;
			ambientSumSq += a * a;
			count += 1.0;
			const float4 plane = gPlane[g.y][g.x];
			const float w = exp(-abs(plane.w - dot(plane.xyz, P)) / planeTolerance) * saturate(dot(plane.xyz, N));
			filtered += w * n.rgb;
			filteredWeight += w;
		}
	}
	const float4 mean = sum / count;
	const float4 spatialVariance = max(sumSq / count - mean * mean, 0.0);
	current.rgb = filtered / max(filteredWeight, 1e-6);

	// Reproject with the engine's motion vectors; each bilinear tap must match in depth and normal.
	float2 uv = (pixel + 0.5) * RcpWorkSize;
	float2 prevUV = uv + MotionVectors[WorkToFullPixel((uint2)pixel)];
	const float2 prevPos = prevUV * WorkSize - 0.5;
	float4 history = 0;
	float4 historyMoment = 0;
	float3 historyAmbient = 0;
	float3 stats = 0;
	float confidence = 0;
	[branch] if (HistoryWeight > 0 && all(prevPos > -kHistorySearch) && all(prevPos < WorkSize + kHistorySearch - 1.0))
	{
		float3 prevWS = FrameBuffer::ViewToWorld(P) + FrameBuffer::CameraPosAdjust[0].xyz - FrameBuffer::CameraPreviousPosAdjust[0].xyz;
		float stillZ = mul(FrameBuffer::CameraPreviousViewProjUnjittered[0], float4(prevWS, 1)).w;
		const float tolerance = max(viewZ * 0.05, 1.0);
		const float2 slope = DepthSlope[pixel];
		const int2 base = (int2)floor(prevPos);
		const float2 f = prevPos - base;
		[unroll] for (uint k = 0; k < 4; ++k)
		{
			const int2 tap = base + int2(k & 1, k >> 1);
			float w = ((k & 1) ? f.x : 1 - f.x) * ((k >> 1) ? f.y : 1 - f.y);
			w *= HistoryMatch(tap, viewZ, stillZ, N, tolerance + viewZ * abs(dot(slope, tap - prevPos)));
			history += w * History[tap];
			historyMoment += w * HistoryMoment[tap];
			[branch] if (traceAmbient)
				historyAmbient += w * HistoryAmbient[tap].rgb;
			stats += w * HistoryStats[tap];
			confidence += w;
		}

		// Uncovered this frame (it was behind a railing post or a pillar): last frame usually saw the
		// same surface a pixel or two beside it. Take that history, trusted half as much, rather than
		// starting over and showing one raw frame.
		[branch] if (confidence < kWideConfidence)
		{
			const int2 centre = (int2)floor(prevPos + 0.5);
			float4 wideHistory = 0;
			float4 wideMoment = 0;
			float3 wideAmbient = 0;
			float3 wideStats = 0;
			float wideWeight = 0;
			[loop] for (uint k = 0; k < 25; ++k)
			{
				const int2 offset = (int2)uint2(k % 5u, k / 5u) - 2;
				const int2 tap = centre + offset;
				const float w = HistoryMatch(tap, viewZ, stillZ, N, tolerance + viewZ * abs(dot(slope, tap - prevPos))) * rcp(1.0 + dot(offset, offset));
				[branch] if (w > 0)
				{
					wideHistory += w * History[tap];
					wideMoment += w * HistoryMoment[tap];
					[branch] if (traceAmbient)
						wideAmbient += w * HistoryAmbient[tap].rgb;
					wideStats += w * HistoryStats[tap];
					wideWeight += w;
				}
			}
			if (wideWeight > 1e-3) {
				const float scale = kWideConfidence / wideWeight;
				history = wideHistory * scale;
				historyMoment = wideMoment * scale;
				historyAmbient = wideAmbient * scale;
				stats = wideStats * scale;
				confidence = kWideConfidence;
			}
		}
	}

	float4 result = current;
	float3 newStats = float3(1, 0, 0);
	[branch] if (confidence > 1e-3)
	{
		history /= confidence;
		stats /= confidence;

		// History may stray from this frame's 3x3 mean by its spread in space and over time, no further.
		const float3 temporalSigma = stats.y * mean.rgb / max(Luminance(mean.rgb), 1e-6);
		const float4 sigma = sqrt(spatialVariance + float4(temporalSigma * temporalSigma, stats.z * stats.z));
		history = clamp(history, mean - kClampSigma * sigma, mean + kClampSigma * sigma);

		const float frames = min(stats.x * confidence + 1.0, 1.0 / (1.0 - HistoryWeight));
		const float alpha = 1.0 / frames;
		const float2 delta = float2(Luminance(current.rgb) - Luminance(history.rgb), current.a - history.a);
		const float2 variance = (1.0 - alpha) * (stats.yz * stats.yz + alpha * delta * delta);
		result = lerp(history, current, alpha);
		moment = lerp(historyMoment / confidence, moment, alpha);
		const float3 ambientMean = ambientSum / count;
		const float3 ambientSigma = sqrt(max(ambientSumSq / count - ambientMean * ambientMean, 0.0) + stats.z * stats.z);
		ambient = lerp(clamp(historyAmbient / confidence, ambientMean - kClampSigma * ambientSigma, ambientMean + kClampSigma * ambientSigma), ambient, alpha);
		newStats = float3(frames, sqrt(variance));
	}
	OutIrradianceAO[pixel] = result;
	OutStats[pixel] = newStats;
	OutMoment[pixel] = moment;
	OutAmbient[pixel] = float4(ambient, 1);
}
