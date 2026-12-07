// One deterministic ray per work pixel along the mirror reflection direction. Roughness is not
// sampled stochastically: the hit is shaded from a radiance mip matched to the reflection cone's
// footprint, so the result has no noise to denoise and stays stable from frame to frame.
// Output, premultiplied so the upsample filters it linearly: rgb = traced radiance x confidence,
// plus the world probes (Probes.hlsli, read where the ray stays open in their grid) over the rest; a = weight left for the composite's cubemap,
// (1 - confidence) x occlusion x the share the probes leave. A ray that runs into
// the back of a surface lowers the occlusion term, so the cubemap does not shine through walls
// and from under furniture. The composite computes cubemap x a + rgb.

#include "RadianceReflections/Common.hlsli"
#include "RadianceReflections/Probes.hlsli"
#include "RadianceReflections/Terrain.hlsli"
#include "Common/ReflectionCapture.hlsli"
TextureCube<float4> CapturePosition : register(t20);
TextureCube<float4> CaptureRaw : register(t21);

Texture2D<float> Depth : register(t0);
Texture2D<float4> NormalRough : register(t1);
Texture2D<float4> Radiance : register(t2);
Texture2D<float2> Moments : register(t3);  // view z, z^2, mipped like Radiance

RWTexture2D<float4> OutReflection : register(u0);
RWTexture2D<float2> OutSource : register(u2); // kind 0 cubemap, 1 screen, 2 probe, 3 terrain, 4 rough RC, 5 capture; terrain packs world XY (Common.hlsli)
RWTexture2D<float> OutHitDist : register(u1);  // ray length to the hit, game units; 0 for no hit

static const uint kRefineSteps = 8;
static const uint kRadianceMips = 6;

float SceneZ(float2 uv)
{
	return Depth.SampleLevel(samplerPointClamp, WorkToTexUV(uv), 0);
}

// The cache can be incomplete. Outdoors it contributes at most half of the unresolved ray,
// leaving real terrain and cubemap coverage available beyond the local clipmap.
float4 ReflectionFallback(float3 P, float3 N, float3 R, float3 probeDir, float roughness, out float terrainT, out float terrainShare, out float captureShare)
{
	float4 cached = ProbeReflection(P, N, probeDir, true, false);
	if (ProbeFlags & 8u) cached *= 0.5;
	terrainT = 0;
	float4 terrain = 0;
	[branch] if (cached.a < 0.999) terrain = TerrainReflection(P, N, R, roughness, terrainT);
	terrainShare=(1-cached.a)*terrain.a;
	captureShare=0;
	float4 result = cached + (1-cached.a) * terrain;
	[branch] if ((ProbeFlags & 16u) && result.a < 0.999) {
		float3 pos = FrameBuffer::ViewToWorld(P);
		float3 n = normalize(FrameBuffer::ViewToWorld(N,false));
		float3 d = normalize(FrameBuffer::ViewToWorld(R,false));
		float4 capture=(1-result.a)*ReflectionCapture(CapturePosition,CaptureRaw,samplerPointClamp,CaptureDelta,pos+n*8,d,roughness,TerrainDistance);
		captureShare=capture.a;
		result += capture;
	}
	[branch] if ((ProbeFlags & kProbeFar) && result.a < 0.999) {
		float3 pos = FrameBuffer::ViewToWorld(P);
		float3 n = normalize(FrameBuffer::ViewToWorld(N, false));
		float3 d = normalize(FrameBuffer::ViewToWorld(probeDir, false));
		result.rgb += (1-result.a) * FarLightMS(pos, n, d);
		result.a += (1-result.a) * saturate(FarSky);
	}
	if (terrainShare < 0.01) terrainT = 0;
	return result;
}

[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID) {
	if (any(dtid.xy >= WorkSize))
		return;

	const float2 uv = (dtid.xy + 0.5) * RcpWorkSize;
	const float viewZ = Depth[dtid.xy];
	const float4 nr = NormalRough[dtid.xy];
	const float roughness = nr.w;

	// The sky (marked fully rough by the prep) reflects nothing.
	if (viewZ <= 0 || viewZ >= SharedData::GetScreenDepth(FrameBuffer::FarPlaneDepth()) * 0.999 || dot(nr.xyz,nr.xyz) < 0.25) {
		OutReflection[dtid.xy] = float4(0, 0, 0, 1);
		OutHitDist[dtid.xy] = 0;
		OutSource[dtid.xy] = 0;
		return;
	}

	const float3 P = UVToViewPosition(uv, viewZ);
	const float3 N = nr.xyz;
	const float3 R = reflect(normalize(P), N);
	// The probes are read along the GGX lobe's dominant direction, which leans from the mirror
	// direction toward the normal as roughness grows (Lagarde & de Rousiers, Moving Frostbite to PBR).
	// Along the bare mirror direction a rough surface's probe light swings with the viewing angle, so
	// an object darkens and brightens as it crosses the screen.
	const float lobeAlpha = roughness * roughness;
	const float3 probeDir = normalize(lerp(N, R, (1 - lobeAlpha) * (sqrt(1 - lobeAlpha) + lobeAlpha)));

	// Surfaces too rough to trace take the world probes, or RC's resolved GI (Probes.hlsli), and the
	// cubemap what they leave; skipping the trace for them is what keeps matte scenes cheap.
	if (roughness >= RoughnessCutoff) {
		const float4 probe = ProbeReflection(P, N, probeDir, false, true);
		float4 result = float4(probe.rgb, 1 - probe.a);
		// Past the cutoff the light hands over to RC's resolved GI, the directional probes fading out
		// over the next quarter of the roughness range so the handover does not show as a line.
		[branch] if (ProbeFlags & kProbeRcLight)
			result = lerp(result, RcRoughReflection(uv), saturate((roughness - RoughnessCutoff) * 4.0));
		OutReflection[dtid.xy] = float4(result.rgb * Strength, result.a);
		OutHitDist[dtid.xy] = 0;
		OutSource[dtid.xy] = float2((ProbeFlags & kProbeRcLight) ? 4 : (probe.a > 0.1 ? 2 : 0), 0);
		return;
	}

	// Clip the ray to just in front of the near plane so it projects everywhere along its length.
	float maxT = MaxDistance;
	if (R.z < 0)
		maxT = max(0.0, min(maxT, (P.z - 1.0) / -R.z));

	// Steps grow quadratically: dense near the surface for contact detail, sparse further out.
	// A 4x4 Bayer offset per pixel staggers the step positions between neighbours, so the
	// stair-stepping of long steps turns into a fine pattern instead of coherent bands. With the
	// temporal pass on, the offset also advances every frame (golden ratio) so accumulation
	// averages the pattern away; with it off the offset stays fixed so it cannot flicker.
	// The origin is pushed off the surface by a work pixel's footprint to avoid self-hits.
	static const float kBayer[16] = { 0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5 };
	float dither = (kBayer[(dtid.y & 3) * 4 + (dtid.x & 3)] + 0.5) / 16.0;
	if (HistoryWeight > 0)
		dither = frac(dither + (FrameIndex & 1023) * 0.6180339887);
	const float pixelSize = viewZ * abs(NDCToViewMul.y) * RcpWorkSize.y;
	const float3 origin = P + N * pixelSize;
	if (R.z < 0) maxT = min(maxT, max(0.0, (origin.z - 1.0) / -R.z));
	float prevT = 0;
	float hitT = -1;
	float2 hitUV = 0;
	[loop] for (uint s = 1; s <= StepCount; ++s)
	{
		const float f = (s - 1 + dither) / StepCount;
		const float t = maxT * f * f;
		const float3 q = origin + R * t;
		const float2 quv = ViewPositionToUV(q);
		if (any(quv < 0) || any(quv > 1))
			break;
		const float depthDiff = q.z - SceneZ(quv);
		// The window widens by how far the ray moved in depth this step, so long late steps
		// still catch surfaces without accepting everything behind them.
		if (depthDiff > 0 && depthDiff < Thickness + abs(R.z) * (t - prevT)) {
			// Binary refinement between the last step in front and this one behind.
			float lo = prevT, hi = t;
			[unroll] for (uint r = 0; r < kRefineSteps; ++r)
			{
				const float mid = 0.5 * (lo + hi);
				const float3 m = origin + R * mid;
				if (m.z - SceneZ(ViewPositionToUV(m)) > 0)
					hi = mid;
				else
					lo = mid;
			}
			// The refined point must still sit on the surface, not behind a foreground edge.
			const float3 h = origin + R * hi;
			hitUV = ViewPositionToUV(h);
			if (h.z - SceneZ(hitUV) < Thickness)
				hitT = hi;
			break;
		}
		prevT = t;
	}


	if (hitT < 0) {
		float terrainT,terrainShare,captureShare;
		const float4 fallback = ReflectionFallback(P, N, R, probeDir, roughness, terrainT,terrainShare,captureShare);
		OutReflection[dtid.xy] = float4(fallback.rgb * Strength, 1 - fallback.a);
		bool terrainDominant=terrainT>0 && terrainShare>=max(captureShare,fallback.a-terrainShare-captureShare) && terrainShare>=1-fallback.a;
		bool captureDominant=captureShare>0 && captureShare>=max(terrainShare,fallback.a-terrainShare-captureShare) && captureShare>=1-fallback.a;
		OutHitDist[dtid.xy] = terrainDominant ? terrainT : 0;
		OutSource[dtid.xy] = terrainDominant ? EncodeTerrainSource((TerrainRayOriginMS(P, N) + FrameBuffer::CameraPosAdjust[0].xyz + TerrainRayDirectionWS(R) * terrainT).xy) : float2(captureDominant ? 5 : (fallback.a > 0.1 ? 2 : 0), 0);
		return;
	}

	const float2 hitTexUV = WorkToTexUV(hitUV);
	const float3 hitN = NormalRough.SampleLevel(samplerPointClamp, hitTexUV, 0).xyz;
	const float hitZ = SceneZ(hitUV);

	// Cone footprint at the hit, in work pixels, picks the radiance mip (GGX alpha as the cone's tangent).
	const float alpha = roughness * roughness;
	const float footprint = hitT * alpha * WorkSize.y / (abs(NDCToViewMul.y) * max(hitZ, 1.0));
	float mip = min(log2(max(footprint, 1.0)), kRadianceMips - 1);

	// A coarse mip averages everything under its footprint, so at a silhouette it mixes the hit
	// surface with whatever sits in front of or behind it, and a bright foreground bleeds onto the
	// background it hides. The depth moments say what that mip averaged: when its mean is off the
	// hit's depth or its spread is wide, it straddles a depth edge, so step to a finer mip until it
	// fits. The tolerance grows with the mip because a sloped surface legitimately spans more depth
	// under a wider footprint. A flat patch passes at the first test, so the extra taps land mostly
	// on edges.
	[loop] while (mip > 0)
	{
		const float2 m = Moments.SampleLevel(samplerLinearClamp, hitTexUV, mip);
		const float sigma = sqrt(max(m.y - m.x * m.x, 0));
		const float tolerance = Thickness + hitZ * 0.02 * (1 + mip);
		if (abs(hitZ - m.x) + sigma < tolerance)
			break;
		mip = max(mip - 1, 0);
	}
	const float3 radiance = Radiance.SampleLevel(samplerLinearClamp, hitTexUV, mip).rgb;

	// Trust in the hit: fades near the screen edges, near the end of the ray and toward the
	// roughness cutoff, so the cubemap takes over smoothly instead of popping.
	const float2 edge = min(hitUV, 1 - hitUV);
	float trust = saturate(min(edge.x, edge.y) / max(EdgeFade, 1e-3));
	trust *= 1 - smoothstep(0.75, 1.0, hitT / MaxDistance);
	trust *= 1 - smoothstep(RoughnessCutoff * 0.7, RoughnessCutoff, roughness);

	// A front-facing hit is shown; a back-facing one means the ray ran into the far side of
	// something, so instead of showing it, it occludes the cubemap.
	const float facing = saturate(-dot(hitN, R) * 4.0);
	const float confidence = trust * facing;
	const float occlusion = 1 - trust * (1 - facing) * OcclusionStrength;

	// What the hit does not cover goes to the probes, then the cubemap, both dimmed by the occlusion.
	const float rest = (1 - confidence) * occlusion;
	float terrainT = 0,terrainShare=0,captureShare=0;
	float4 fallback = 0;
	[branch] if (rest > 1e-3) fallback = ReflectionFallback(P, N, R, probeDir, roughness, terrainT,terrainShare,captureShare);
	OutReflection[dtid.xy] = float4((radiance * confidence + fallback.rgb * rest) * Strength, rest * (1 - fallback.a));
	const bool terrainDominant = terrainT > 0 && rest*terrainShare >= confidence && terrainShare >= max(captureShare, max(1-fallback.a,fallback.a-terrainShare-captureShare));
	const bool captureDominant=captureShare>0 && rest*captureShare>=confidence && captureShare>=max(terrainShare,max(1-fallback.a,fallback.a-terrainShare-captureShare));
	const float distance = terrainDominant ? terrainT : (captureDominant ? 0 : hitT);
	OutHitDist[dtid.xy] = distance;
	OutSource[dtid.xy] = terrainDominant ? EncodeTerrainSource((TerrainRayOriginMS(P, N) + FrameBuffer::CameraPosAdjust[0].xyz + TerrainRayDirectionWS(R) * terrainT).xy) : float2(captureDominant ? 5 : 1, distance);
}
