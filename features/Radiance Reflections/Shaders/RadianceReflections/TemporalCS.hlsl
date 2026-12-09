// Temporal accumulation; history matching mirrors RadianceCascades/ResolveCS.hlsl, plus reprojection of the reflected hit.

#include "Common/Color.hlsli"
#include "Common/ReflectionTerrain.hlsli"
#include "RadianceReflections/Common.hlsli"

Texture2D<float4> Current : register(t0);
Texture2D<float4> History : register(t1);
Texture2D<float2> MotionVectors : register(t2);  // full resolution, uv units
Texture2D<float> Depth : register(t3);
Texture2D<float> PrevDepth : register(t4);
Texture2D<float> HitDist : register(t5);
Texture2D<float4> NormalRough : register(t6);
Texture2D<float4> PrevStats : register(t7);  // frames accumulated, temporal sigma of luminance and of the cubemap weight
Texture2D<float4> NormalWS : register(t8);
Texture2D<float4> PrevNormalWS : register(t9);
Texture2D<float2> CurrentSource : register(t10);
Texture2D<float2> PreviousSource : register(t11);
Texture2D<float> TerrainHeight : register(t12);

RWTexture2D<float4> OutHistory : register(u0);
RWTexture2D<float4> OutStats : register(u1);

static const float kClampSigma = 1.5;
static const float kWideConfidence = 0.5;
static const float kMaxSlope = 0.2;

struct Reprojection
{
	float4 value;
	float3 stats;
	float confidence;
};

// Return a value instead of threading decoded coordinates and heights through out parameters.
bool TerrainHistoryMatches(float2 source, float2 previousSource, float hitT, float roughness)
{
	bool matches = false;
	[branch] if (TerrainFlags & 1u)
	{
		const float2 nowXY = TerrainSourceCoordinates(source);
		const float2 oldXY = TerrainSourceCoordinates(previousSource);
		const float2 nowUV = ReflectionTerrainUV(nowXY);
		const float2 oldUV = ReflectionTerrainUV(oldXY);
		[branch] if (TerrainSourceCoordinatesValid(source, nowXY) && TerrainSourceCoordinatesValid(previousSource, oldXY) &&
					 ReflectionTerrainUVValid(nowUV) && ReflectionTerrainUVValid(oldUV))
		{
			const float nowZ = ReflectionTerrainHeightAtUV(TerrainHeight, samplerLinearClamp, nowUV);
			const float oldZ = ReflectionTerrainHeightAtUV(TerrainHeight, samplerLinearClamp, oldUV);
			const float terrainTolerance = max(32.0, hitT * max(0.02, roughness * roughness));
			matches = length(float3(nowXY - oldXY, nowZ - oldZ)) < terrainTolerance;
		}
	}
	return matches;
}

float HistoryMatch(int2 tap, float expectZ, float stillZ, float3 nWS, float tolerance, float2 source, float hitT, float roughness)
{
	float match = 0.0;
	[branch] if (all(tap >= 0) && all(tap < (int2)WorkSize))
	{
		[branch] if (PrevStats[tap].x > 0.0)
		{
			const float2 previousSource = PreviousSource[tap];
			const uint kind = ReflectionSourceKind(source);
			const uint oldKind = ReflectionSourceKind(previousSource);
			// Stochastic screen/probe/cubemap contributions may trade dominance each frame.
			// Terrain and position-aware capture histories must not mix with other sources.
			bool sourceMatches = !(kind != oldKind && (kind == 3u || oldKind == 3u || kind == 5u || oldKind == 5u || kind == 4u || oldKind == 4u));
			[branch] if (sourceMatches && kind == 3u)
				sourceMatches = TerrainHistoryMatches(source, previousSource, hitT, roughness);
			[branch] if (sourceMatches)
			{
				const float prevZ = PrevDepth[tap];
				const float change = min(abs(prevZ - expectZ), abs(prevZ - stillZ));
				match = saturate(1.0 - change / tolerance) * saturate((dot(PrevNormalWS[tap].xyz, nWS) - 0.5) / 0.3);
			}
		}
	}
	return match;
}

Reprojection Reproject(float2 prevPos, float expectZ, float stillZ, float3 nWS, float tolerance, float2 slope, bool search, float2 source, float hitT, float roughness)
{
	Reprojection r = (Reprojection)0;
	const int2 base = (int2)floor(prevPos);
	const float2 f = prevPos - base;
	[unroll] for (uint k = 0; k < 4; ++k)
	{
		const int2 tap = base + int2(k & 1, k >> 1);
		float w = ((k & 1) ? f.x : 1 - f.x) * ((k >> 1) ? f.y : 1 - f.y);
		w *= HistoryMatch(tap, expectZ, stillZ, nWS, tolerance + expectZ * abs(dot(slope, tap - prevPos)), source, hitT, roughness);
		[branch] if (w > 0)
		{
			r.value += w * History[tap];
			r.stats += w * PrevStats[tap].xyz;
			r.confidence += w;
		}
	}
	[branch] if (search && r.confidence < kWideConfidence)
	{
		const int2 centre = (int2)floor(prevPos + 0.5);
		float4 value = 0;
		float3 stats = 0;
		float weight = 0;
		[loop] for (uint k = 0; k < 25; ++k)
		{
			const int2 offset = (int2)uint2(k % 5u, k / 5u) - 2;
			const int2 tap = centre + offset;
			const float w = HistoryMatch(tap, expectZ, stillZ, nWS, tolerance + expectZ * abs(dot(slope, tap - prevPos)), source, hitT, roughness) * rcp(1.0 + dot(offset, offset));
			[branch] if (w > 0)
			{
				value += w * History[tap];
				stats += w * PrevStats[tap].xyz;
				weight += w;
			}
		}
		if (weight > 1e-3) {
			r.value = value * (kWideConfidence / weight);
			r.stats = stats * (kWideConfidence / weight);
			r.confidence = kWideConfidence;
		}
	}
	return r;
}

float SlopeAxis(float centre, float before, float after)
{
	const float forward = after - centre;
	const float backward = centre - before;
	const float slope = (abs(forward) < abs(backward) ? forward : backward) / max(centre, 1e-3);
	return abs(slope) < kMaxSlope ? slope : 0.0;
}

[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID) {
	if (any(dtid.xy >= WorkSize))
		return;

	const int2 pixel = (int2)dtid.xy;
	const int2 last = (int2)WorkSize - 1;
	float4 current = Current[pixel];
	const float viewZ = Depth[pixel];
	const float4 nr = NormalRough[pixel];
	const float3 nWS = NormalWS[pixel].xyz;
	const float2 uv = (pixel + 0.5) * RcpWorkSize;
	const float3 P = UVToViewPosition(uv, viewZ);

	if (nr.w >= kSkipRoughness) {
		OutHistory[pixel] = current;
		OutStats[pixel] = 0;
		return;
	}

	float4 m1 = 0, m2 = 0;
	float count = 0;
	float4 filtered = 0;
	float filteredWeight = 0;
	const float planeTolerance = max(viewZ * 0.05, 1.0);
	[unroll] for (int y = -1; y <= 1; ++y)
		[unroll] for (int x = -1; x <= 1; ++x)
	{
		const int2 q = clamp(pixel + int2(x, y), 0, last);
		const float4 qnr = NormalRough[q];
		if (qnr.w >= kSkipRoughness && any(int2(x, y) != 0))
			continue;
		const float4 c = Current[q];
		m1 += c;
		m2 += c * c;
		count += 1.0;
		const float3 Pq = UVToViewPosition((q + 0.5) * RcpWorkSize, Depth[q]);
		const float w = exp(-abs(dot(Pq - P, nr.xyz)) / planeTolerance) * saturate(dot(qnr.xyz, nr.xyz));
		filtered += w * c;
		filteredWeight += w;
	}
	m1 /= count;
	const float4 spatialVariance = max(m2 / count - m1 * m1, 0);
	const float glossy = saturate((nr.w - kMirrorRoughness) / max(RoughnessCutoff - kMirrorRoughness, 1e-3));
	current = lerp(current, filtered / max(filteredWeight, 1e-6), glossy);

	const float2 slope = float2(
		SlopeAxis(viewZ, Depth[clamp(pixel - int2(1, 0), 0, last)], Depth[clamp(pixel + int2(1, 0), 0, last)]),
		SlopeAxis(viewZ, Depth[clamp(pixel - int2(0, 1), 0, last)], Depth[clamp(pixel + int2(0, 1), 0, last)]));
	const float tolerance = max(viewZ * 0.05, 1.0);

	const float3 prevWS = FrameBuffer::ViewToWorld(P) + FrameBuffer::CameraPosAdjust[0].xyz - FrameBuffer::CameraPreviousPosAdjust[0].xyz;
	const float stillZ = mul(FrameBuffer::CameraPreviousViewProjUnjittered[0], float4(prevWS, 1)).w;

	Reprojection history = (Reprojection)0;
	[branch] if (HistoryWeight > 0)
	{
		const float2 prevUV = uv + MotionVectors.SampleLevel(samplerPointClamp, uv * FullUVScale, 0);
		const float2 source = CurrentSource[pixel];
		const uint kind = ReflectionSourceKind(source);
		const float hitT = HitDist[pixel];
		if (all(prevUV >= 0) && all(prevUV < 1))
			history = Reproject(prevUV * WorkSize - 0.5, viewZ, stillZ, nWS, tolerance, slope, kind != 3u, source, hitT, nr.w);

		// Reflected point seen through the reflecting plane from last frame's camera, which sits at the origin of prevWS.
		const float mirror = 1 - glossy;
		[branch] if (hitT > 0 && mirror > 0 && (kind == 1u || kind == 3u))
		{
			float3 virtualWS = FrameBuffer::ViewToWorld(P + normalize(P) * hitT);
			if (kind == 3u) {
				const float3 normalVS = nr.xyz;
				const float3 rayVS = reflect(normalize(P), normalVS);
				const float3 hit = TerrainRayOriginMS(P, normalVS) + TerrainRayDirectionWS(rayVS) * hitT;
				const float3 surface = FrameBuffer::ViewToWorld(P);
				const float3 n = nWS;
				virtualWS = hit - 2 * n * dot(hit - surface, n);
			}
			virtualWS += FrameBuffer::CameraPosAdjust[0].xyz - FrameBuffer::CameraPreviousPosAdjust[0].xyz;
			const float along = dot(nWS, virtualWS);
			const float scale = abs(along) > 1e-3 ? dot(nWS, prevWS) / along : -1.0;
			[branch] if (scale > 0 && scale <= 1)
			{
				const float4 clip = mul(FrameBuffer::CameraPreviousViewProjUnjittered[0], float4(virtualWS * scale, 1));
				const float2 virtualUV = clip.xy / max(clip.w, 1e-6) * float2(0.5, -0.5) + 0.5;
				Reprojection reflected = (Reprojection)0;
				if (clip.w > 0 && all(virtualUV >= 0) && all(virtualUV < 1))
					reflected = Reproject(virtualUV * WorkSize - 0.5, clip.w, clip.w, nWS, tolerance, slope, false, source, hitT, nr.w);
				const float mix = history.confidence > 0 ? mirror * reflected.confidence : 1.0;
				[branch] if (reflected.confidence > 0)
				{
					const float hs = rcp(max(history.confidence, 1e-6));
					const float rs = rcp(reflected.confidence);
					history.value = lerp(history.value * hs, reflected.value * rs, mix);
					history.stats = lerp(history.stats * hs, reflected.stats * rs, mix);
					history.confidence = lerp(history.confidence, reflected.confidence, mix);
					history.value *= history.confidence;
					history.stats *= history.confidence;
				}
			}
		}
	}

	float4 result = current;
	float4 stats = float4(1, 0, 0, 0);
	[branch] if (history.confidence > 1e-3)
	{
		const float4 h = history.value / history.confidence;
		const float3 s = history.stats / history.confidence;
		const float3 rgbSigma = s.y * m1.rgb / max(Color::RGBToLuminance(m1.rgb), 1e-6);
		const float4 sigma = sqrt(spatialVariance + float4(rgbSigma * rgbSigma, s.z * s.z));
		const float4 clamped = clamp(h, m1 - kClampSigma * sigma, m1 + kClampSigma * sigma);

		const float frames = min(s.x * history.confidence + 1.0, 1.0 / (1.0 - HistoryWeight));
		const float alpha = 1.0 / frames;
		const float2 delta = float2(Color::RGBToLuminance(current.rgb) - Color::RGBToLuminance(clamped.rgb), current.a - clamped.a);
		result = lerp(clamped, current, alpha);
		stats = float4(frames, sqrt((1.0 - alpha) * (s.yz * s.yz + alpha * delta * delta)), 0);
	}
	OutHistory[pixel] = result;
	OutStats[pixel] = stats;
}
