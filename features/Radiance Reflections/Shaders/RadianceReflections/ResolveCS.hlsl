// Ray reuse (Stachowiak 2015): neighbour rays weighted by this pixel's lobe over their pdf; rgb premultiplied, a = cubemap weight.

#include "Common/Color.hlsli"
#include "Common/PreExposure.hlsli"
#include "Common/Random.hlsli"
#include "Common/ReflectionCapture.hlsli"
#include "RadianceReflections/Common.hlsli"
#include "RadianceReflections/Probes.hlsli"
#include "RadianceReflections/Terrain.hlsli"
TextureCube<float4> CapturePosition : register(t20);
TextureCube<float4> CaptureRaw : register(t21);

Texture2D<float> Depth : register(t0);
Texture2D<float4> NormalRough : register(t1);
Texture2D<float4> Radiance : register(t2);
Texture2D<float4> Ray : register(t3);
Texture2D<float2> RayInfo : register(t22);

RWTexture2D<float4> OutReflection : register(u0);
RWTexture2D<float> OutHitDist : register(u1);
RWTexture2D<float2> OutSource : register(u2);

static const uint kReuseTaps = 8;
static const float kMaxReuseRadius = 3.0;  // work pixels at the roughness cutoff
static const float kMaxExposedLuminance = 16.0;

// Point radiance at the hit: a screen-space cone blur pulls in bright neighbours at the hit's depth that the lobe never sees.
float3 HitRadiance(float2 hitUV)
{
	const float3 radiance = Radiance.SampleLevel(samplerLinearClamp, WorkToTexUV(hitUV), 0).rgb;
	const float maxLuminance = kMaxExposedLuminance * PreExposure::InverseScale;
	const float luminance = Color::RGBToLuminance(radiance);
	return luminance > maxLuminance ? radiance * (maxLuminance / luminance) : radiance;
}

// The cache can be incomplete. Outdoors it contributes at most half of the unresolved ray,
// leaving real terrain and cubemap coverage available beyond the local clipmap.
float4 ReflectionFallback(float3 P, float3 N, float3 R, float3 probeDir, float roughness, out float terrainT, out float terrainShare, out float captureShare)
{
	float4 cached = ProbeReflection(P, N, probeDir, true, false);
	if (ProbeFlags & 8u)
		cached *= 0.5;
	terrainT = 0;
	float4 terrain = 0;
	[branch] if (cached.a < 0.999) terrain = TerrainReflection(P, N, R, roughness, terrainT);
	terrainShare = (1 - cached.a) * terrain.a;
	captureShare = 0;
	float4 result = cached + (1 - cached.a) * terrain;
	[branch] if ((ProbeFlags & 16u) && result.a < 0.999)
	{
		float3 pos = FrameBuffer::ViewToWorld(P);
		float3 n = normalize(FrameBuffer::ViewToWorld(N, false));
		float3 d = normalize(FrameBuffer::ViewToWorld(R, false));
		float4 capture = (1 - result.a) * ReflectionCapture(CapturePosition, CaptureRaw, samplerPointClamp, CaptureDelta, pos + n * 8, d, roughness, TerrainDistance);
		captureShare = capture.a;
		result += capture;
	}
	[branch] if ((ProbeFlags & kProbeFar) && result.a < 0.999)
	{
		float3 pos = FrameBuffer::ViewToWorld(P);
		float3 n = normalize(FrameBuffer::ViewToWorld(N, false));
		float3 d = normalize(FrameBuffer::ViewToWorld(probeDir, false));
		result.rgb += (1 - result.a) * FarLightMS(pos, n, d);
		result.a += (1 - result.a) * saturate(FarSky);
	}
	if (terrainShare < 0.01)
		terrainT = 0;
	return result;
}

[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID) {
	if (any(dtid.xy >= WorkSize))
		return;

	const float2 uv = (dtid.xy + 0.5) * RcpWorkSize;
	const float viewZ = Depth[dtid.xy];
	const float4 nr = NormalRough[dtid.xy];
	const float roughness = nr.w;

	if (roughness >= kSkipRoughness || viewZ <= 0 || dot(nr.xyz, nr.xyz) < 0.25 || viewZ >= SharedData::GetScreenDepth(FrameBuffer::FarPlaneDepth()) * 0.999) {
		OutReflection[dtid.xy] = float4(0, 0, 0, 1);
		OutHitDist[dtid.xy] = 0;
		OutSource[dtid.xy] = 0;
		return;
	}

	const float3 P = UVToViewPosition(uv, viewZ);
	const float3 N = nr.xyz;
	const float3 V = -normalize(P);
	const float NdotV = max(dot(N, V), 1e-4);
	const float alpha = roughness * roughness;
	const float alpha2 = alpha * alpha;
	const float3 R = reflect(-V, N);
	const float3 probeDir = normalize(lerp(N, R, (1 - alpha) * (sqrt(1 - alpha) + alpha)));

	// Surfaces too rough to trace take the world probes, or RC's resolved GI, and the cubemap what they leave.
	if (roughness >= RoughnessCutoff) {
		const float4 probe = ProbeReflection(P, N, probeDir, false, true);
		float4 result = float4(probe.rgb, 1 - probe.a);
		[branch] if (ProbeFlags & kProbeRcLight)
			result = lerp(result, RcRoughReflection(uv), saturate((roughness - RoughnessCutoff) * 4.0));
		OutReflection[dtid.xy] = float4(result.rgb * Strength, result.a);
		OutHitDist[dtid.xy] = 0;
		OutSource[dtid.xy] = float2(4, 0);
		return;
	}

	const bool mirror = roughness < kMirrorRoughness;
	const float radius = lerp(1.0, kMaxReuseRadius, saturate((roughness - kMirrorRoughness) / max(RoughnessCutoff - kMirrorRoughness, 1e-3)));
	const uint3 h = Random::pcg3d(uint3(dtid.xy, 0x2468ace0u));
	const float angle = 2.0 * Math::PI * ((h.x >> 16) / 65536.0 + 0.25 * (FrameIndex & 3));
	const float2x2 rotation = float2x2(cos(angle), -sin(angle), sin(angle), cos(angle));
	const float planeTolerance = max(viewZ * 0.02, 1.0);

	float3 radianceSum = 0;
	float fallbackSum = 0;
	float weightSum = 0;
	float hitDistSum = 0;
	float hitWeightSum = 0;
	const uint taps = mirror ? 1 : kReuseTaps + 1;
	[loop] for (uint k = 0; k < taps; ++k)
	{
		int2 q = (int2)dtid.xy;
		float geometry = 1.0;
		[branch] if (k > 0)
		{
			const float r = sqrt((k - 0.5) / kReuseTaps) * radius;
			const float phi = k * 2.39996323;
			const int2 offset = (int2)round(mul(rotation, float2(cos(phi), sin(phi)) * r));
			if (all(offset == 0))
				continue;
			q = clamp(q + offset, 0, (int2)WorkSize - 1);
			const float4 qnr = NormalRough[q];
			const float3 Pq = UVToViewPosition((q + 0.5) * RcpWorkSize, Depth[q]);
			const float facing = saturate(dot(qnr.xyz, N));
			geometry = exp(-abs(dot(Pq - P, N)) / planeTolerance) * facing * facing;
		}

		const float4 ray = Ray[q];
		[branch] if (ray.w <= 0 || geometry < 1e-3) continue;
		const float2 info = RayInfo[q];
		const bool hit = info.x > 0;
		const float3 toHit = ray.xyz - P;
		if (hit && dot(toHit, toHit) < 1e-6)
			continue;
		const float3 L = hit ? normalize(toHit) : ray.xyz;
		const float NdotL = dot(N, L);
		if (NdotL <= 0)
			continue;
		const float NdotH = saturate(dot(N, normalize(V + L)));

		float w = geometry;
		if (!mirror)
			w *= SpecularLobe(alpha2, NdotV, NdotL, NdotH) / max(ray.w, 1e-4);

		[branch] if (hit)
		{
			const float distance = length(toHit);
			radianceSum += w * info.x * HitRadiance(ViewToScreen(ray.xyz).xy);
			hitDistSum += w * info.x * distance;
			hitWeightSum += w * info.x;
		}
		fallbackSum += w * (1 - info.x) * info.y;
		weightSum += w;
	}

	float3 traced = 0;
	float share = 1;
	if (weightSum > 1e-6) {
		traced = radianceSum / weightSum;
		share = fallbackSum / weightSum;
	}
	float terrainT = 0, terrainShare = 0, captureShare = 0;
	float4 fallback = 0;
	[branch] if (share > 1e-3)
		fallback = ReflectionFallback(P, N, R, probeDir, roughness, terrainT, terrainShare, captureShare);
	OutReflection[dtid.xy] = float4((traced + fallback.rgb * share) * Strength, share * (1 - fallback.a));
	const float screenShare = hitWeightSum / max(weightSum, 1e-6);
	const float otherShare = max(1 - fallback.a, fallback.a - terrainShare - captureShare);
	const bool terrainDominant = terrainT > 0 && share * terrainShare >= screenShare && terrainShare >= max(captureShare, otherShare);
	const bool captureDominant = captureShare > 0 && share * captureShare >= screenShare && captureShare >= max(terrainShare, otherShare);
	const float distance = terrainDominant ? terrainT : (captureDominant ? 0 : (hitWeightSum > 1e-6 ? hitDistSum / hitWeightSum : 0));
	OutHitDist[dtid.xy] = distance;
	OutSource[dtid.xy] = terrainDominant ? EncodeTerrainSource((TerrainRayOriginMS(P, N) + FrameBuffer::CameraPosAdjust[0].xyz + TerrainRayDirectionWS(R) * terrainT).xy) : float2(captureDominant ? 5 : (screenShare >= share && distance > 0 ? 1 : (fallback.a > 0.1 ? 2 : 0)), distance);
}
