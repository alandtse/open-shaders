// Denoiser, step 1: accumulates the traced reflection over frames on the half-resolution grid.
// The trace advances its per-pixel step offset every frame while this runs, so averaging turns
// step banding and the offset pattern into a smooth result, and a low step count stays clean.
//
// A reflection moves like an object behind the mirror, not like the surface, so smooth surfaces
// take history from where their reflected hit was last frame (the hit pushed along the view ray
// by its ray length); rough ones, whose blurred reflection barely shifts, use the surface's motion.
//
// Values are the trace's premultiplied output (rgb traced radiance x confidence, a cubemap
// weight), which blend linearly. History is reprojected with the engine's motion vectors (the
// surface's motion), dropped where depth changed (disocclusion), and clamped to the mean +-
// kClampSigma standard deviations of the current 3x3 neighbourhood, widened by how much the pixel
// itself has varied over time: tight enough that a stale value cannot linger, loose enough that the
// noise itself is not clamped back in. The temporal term matters where the signal is smooth in space
// but changes from frame to frame, such as the world probes refreshing under a rough surface: the
// spatial spread there is near zero, so a spatial clamp alone would pin history to the current frame
// and pass every refresh straight through. Mirrors the clamp in RadianceCascades/ResolveCS.hlsl.

#include "Common/Color.hlsli"
#include "RadianceReflections/Common.hlsli"
#include "Common/ReflectionTerrain.hlsli"

Texture2D<float4> Current : register(t0);
Texture2D<float4> History : register(t1);
Texture2D<float2> MotionVectors : register(t2);  // full resolution, uv units
Texture2D<float> Depth : register(t3);
Texture2D<float> PrevDepth : register(t4);
Texture2D<float> HitDist : register(t5);
Texture2D<float4> NormalRough : register(t6);
Texture2D<float2> PrevTemporalSigma : register(t7);  // luminance, cubemap weight

Texture2D<float2> CurrentSource : register(t8);
Texture2D<float2> PreviousSource : register(t9);
Texture2D<float> TerrainHeight : register(t10);  // reuse Terrain Shadows to recover hit elevation from packed world XY

RWTexture2D<float4> OutHistory : register(u0);
RWTexture2D<float2> OutTemporalSigma : register(u1);

static const float kClampSigma = 1.25;

[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID) {
	if (any(dtid.xy >= WorkSize))
		return;

	const float4 current = Current[dtid.xy];
	if (HistoryWeight <= 0) {
		OutHistory[dtid.xy] = current;
		OutTemporalSigma[dtid.xy] = 0;
		return;
	}
	float4 m1 = 0, m2 = 0;
	[unroll] for (int y = -1; y <= 1; ++y)
		[unroll] for (int x = -1; x <= 1; ++x)
		{
			const float4 c = Current[clamp((int2)dtid.xy + int2(x, y), 0, (int2)WorkSize - 1)];
			m1 += c;
			m2 += c * c;
		}
	m1 /= 9.0;
	const float4 sigma = sqrt(max(m2 / 9.0 - m1 * m1, 0));

	const float2 uv = (dtid.xy + 0.5) * RcpWorkSize;
	const float2 prevUV = uv + MotionVectors.SampleLevel(samplerPointClamp, uv * FullUVScale, 0);
	float weight = HistoryWeight;
	if (any(prevUV < 0) || any(prevUV > 1))
		weight = 0;
	const uint2 prevPixel = min((uint2)(saturate(prevUV) * WorkSize), WorkSize - 1);
	const float viewZ = Depth[dtid.xy];
	// Disocclusion is judged at the surface: the history is only valid where the surface was seen.
	weight *= saturate(1.0 - abs(PrevDepth[prevPixel] - viewZ) / max(viewZ * 0.05, 1.0));

	const float2 src = CurrentSource[dtid.xy];
	float2 historyUV=prevUV;
	const float hitT=HitDist[dtid.xy];
	const uint sourceKind = ReflectionSourceKind(src);
	bool terrain = sourceKind == 3u;
	const float3 P=UVToViewPosition(uv,viewZ);
	if (terrain) {
		const float3 normalVS = NormalRough[dtid.xy].xyz;
		const float3 rayVS = reflect(normalize(P), normalVS);
		const float3 hit = TerrainRayOriginMS(P, normalVS) + TerrainRayDirectionWS(rayVS) * hitT;
		float3 surface=FrameBuffer::ViewToWorld(P);
		float3 n=normalize(FrameBuffer::ViewToWorld(normalVS,false));
		float2 hitXY;
		const bool validHit = hitT > 0 && (TerrainFlags & 1u) != 0 && DecodeTerrainSource(src, hitXY);
		float3 delta=FrameBuffer::CameraPosAdjust[0].xyz-FrameBuffer::CameraPreviousPosAdjust[0].xyz;
		// For a static locally planar mirror, reflect the real world hit across the receiver plane.
		float3 virtualPoint=hit-2*n*dot(hit-surface,n);
		float4 clip=mul(FrameBuffer::CameraPreviousViewProjUnjittered[0],float4(virtualPoint+delta,1));
		float4 receiverClip=mul(FrameBuffer::CameraPreviousViewProjUnjittered[0],float4(surface+delta,1));
		if (!validHit || clip.w<=0 || receiverClip.w<=0) weight=0;
		else {
			float2 virtualUV=clip.xy/clip.w*float2(0.5,-0.5)+0.5;
			float mirror=1-saturate(NormalRough[dtid.xy].w/max(RoughnessCutoff,1e-3));
			historyUV=lerp(prevUV,virtualUV,mirror);
			weight=HistoryWeight*saturate(1-abs(PrevDepth[prevPixel]-receiverClip.w)/max(receiverClip.w*0.05,1.0));
			if (any(prevUV<0) || any(prevUV>=1) || any(historyUV<0) || any(historyUV>=1)) weight=0;
		}
	} else if (hitT>0 && sourceKind == 1u) {
		const float2 virtualUV=ViewToPrevUV(P+normalize(P)*hitT);
		const float mirror=1-saturate(NormalRough[dtid.xy].w/max(RoughnessCutoff,1e-3));
		if (all(virtualUV>0) && all(virtualUV<1)) historyUV=lerp(prevUV,virtualUV,mirror);
	}
	uint2 hp=min((uint2)(saturate(historyUV)*WorkSize),WorkSize-1);
	const float2 previousSource = PreviousSource[hp];
	if (sourceKind != ReflectionSourceKind(previousSource)) weight=0;
	if (terrain && weight>0) {
		float2 nowXY, oldXY;
		float nowZ, oldZ;
		// Both hits refer to absolute world coordinates. Recover the terrain surface elevation
		// rather than storing two full XYZ histories; terrain resource/world changes reset history.
		if (DecodeTerrainSource(src, nowXY) && DecodeTerrainSource(previousSource, oldXY) &&
			ReflectionTerrainHeight(TerrainHeight, samplerLinearClamp, nowXY, nowZ) &&
			ReflectionTerrainHeight(TerrainHeight, samplerLinearClamp, oldXY, oldZ)) {
			float tolerance=max(32.0,hitT*max(0.02,NormalRough[dtid.xy].w*NormalRough[dtid.xy].w));
			weight *= saturate(1 - length(float3(nowXY - oldXY, nowZ - oldZ)) / tolerance);
		} else weight = 0;
		// Use validated point taps for terrain so bilinear history cannot mix a different hit/source.
		historyUV=(hp+0.5)*RcpWorkSize;
	}
	if (weight<=0) {
		OutHistory[dtid.xy]=current;
		OutTemporalSigma[dtid.xy]=0;
		return;
	}
	// The spread over time follows the history's reprojection, and starts over where history does.
	const float2 temporalSigma = weight > 0 ? PrevTemporalSigma.SampleLevel(samplerLinearClamp, WorkToTexUV(historyUV), 0) : 0;
	const float3 rgbSigma = temporalSigma.x * m1.rgb / max(Color::RGBToLuminance(m1.rgb), 1e-6);
	const float4 clampSigma = sqrt(sigma * sigma + float4(rgbSigma * rgbSigma, temporalSigma.y * temporalSigma.y));
	const float4 history = clamp(History.SampleLevel(samplerLinearClamp, WorkToTexUV(historyUV), 0), m1 - kClampSigma * clampSigma, m1 + kClampSigma * clampSigma);
	const float4 result = lerp(current, history, weight);
	OutHistory[dtid.xy] = result;

	// Exponential moving variance of how far each frame lands from the accumulated value.
	const float alpha = 1 - weight;
	const float2 delta = float2(Color::RGBToLuminance(current.rgb) - Color::RGBToLuminance(history.rgb), current.a - history.a);
	OutTemporalSigma[dtid.xy] = sqrt(weight * (temporalSigma * temporalSigma + alpha * delta * delta));
}
