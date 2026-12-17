// Diagnostic only. The main snow render, collision and lighting targets are never written.
#include "Common/FrameBuffer.hlsli"
cbuffer Survey : register(b0)
{
	float2 Centre;
	float HalfWidth, Texel;
	float2 WaterCentre;
	float WaterHalf, WaterReady;
	float2 ViewSize;
	float MinRise, MinNormal;
	float2 MapScale, MapOffset;
	float MapRange, AltitudeBias, BlendRange, Accumulation;
	float MinAngle, MaxAngle, ClimateReady, DepthReady;
	float AlbedoGate, SnowGate, MarkerSize, Display;
	float StrideTexels, AlbedoReady, FadeStart, FadeEnd;
	uint FireCount;
	float FireStrength, FireScale, Padding;
	float4 Fires[8];
	float4 WindParams;
};
struct Sample10
{
	float3 xyz;
	uint kind;
	float rise, normalZ, cover, lightness, centrePixels;
	uint zone;
	float windZ, rawSpeed, localSpeed;
};
// 0 outside, 1 no overhead, 2 no LAND reference, 3 terrain, 4 water,
// 5 off screen, 6 depth mismatch, 7 unsupported slope, 8 uncertain,
// 9 dark/chromatic, 10 snow candidate, 11 snow candidate at drop.
#if defined(SURVEY_CS)
#	include "ScreenSpacePhysicalParticles/Core/TransportWind.hlsli"
Texture2D<float> Solid : register(t6);
Texture2D<float> Roof : register(t0);
Texture2D<float> Land : register(t1);
Texture2D<float> Water : register(t2);
Texture2D<float> Map10 : register(t3);
Texture2D<float> SceneZ : register(t4);
Texture2D<float4> Albedo10 : register(t5);
SamplerState LinearClamp10 : register(s0);
RWStructuredBuffer<Sample10> Result : register(u0);

bool validZ(float z) { return isfinite(z) && z > -90000; }
float sampleRoof(int2 p) { return Roof.Load(int3(p, 0)); }
float slopeMagnitude(float z, float a, float b)
{
	// A steep drop on one side should not make the entire eave a vertical wall.
	return min(validZ(a) ? abs(z - a) : 1e6, validZ(b) ? abs(z - b) : 1e6) / Texel;
}
bool dropAt(float z, int2 p)
{
	float h = sampleRoof(p);
	return validZ(h) && z - h > max(32.0, Texel * 7);
}
float climate(float3 w, float nz, float dist)
{
	if (ClimateReady == 0)
		return -1;
	float mapZ = Map10.SampleLevel(LinearClamp10, w.xy * MapScale + MapOffset, 0);
	float regional = (w.z + AltitudeBias + (mapZ - .5) * MapRange) / max(BlendRange, 1);
	float weather = Accumulation * max(MinAngle, nz) * (1 - smoothstep(FadeStart, max(FadeEnd, FadeStart + 1), dist));
	float cover = saturate(max(regional, weather)) * smoothstep(MinAngle, max(MinAngle + .001, MaxAngle), nz);
	float melt = 0;
	[loop] for (uint i = 0; i < min(8u, FireCount); i++)
	{
		float r = max(.01, Fires[i].w * FireScale);
		float3 delta = w - Fires[i].xyz;
		melt = max(melt, 1 - smoothstep(.25 * r * r, r * r, dot(delta, delta)));
	}
	return saturate(cover * (1 - saturate(melt * FireStrength)));
}
uint inspect10(int2 cell, inout Sample10 s)
{
	int dim = int(round(2 * HalfWidth / Texel));
	// Snap to the same world lattice even when the capture scrolls by a partial stride.
	float2 anchor = Centre * float2(1, -1) / Texel;
	int2 shift = int2(round(round(anchor / StrideTexels) * StrideTexels - anchor));
	int2 p = (dim >> 1) + shift + cell * int(StrideTexels);
	if (any(p < 4) || any(p >= dim - 4))
		return 0;
	float z = sampleRoof(p);
	if (!validZ(z))
		return 1;
	float2 xy = Centre + (float2(p) + .5 - dim * .5) * float2(Texel, -Texel);
	s.xyz = float3(xy, z);
	float land = Land.Load(int3(p, 0));
	if (!validZ(land))
		return 2;
	s.rise = z - land;
	if (s.rise < MinRise)
		return 3;
	if (WaterReady != 0) {
		float2 uv = .5 + (xy - WaterCentre) * float2(.5, -.5) / WaterHalf;
		if (all(uv >= 0) && all(uv < 1)) {
			uint ww, wh;
			Water.GetDimensions(ww, wh);
			float waterZ = Water.Load(int3(int2(uv * float2(ww, wh)), 0));
			if (validZ(waterZ) && z <= waterZ + 1)
				return 4;
		}
	}
	float2 slope = float2(slopeMagnitude(z, sampleRoof(p - int2(1, 0)), sampleRoof(p + int2(1, 0))),
		slopeMagnitude(z, sampleRoof(p - int2(0, 1)), sampleRoof(p + int2(0, 1))));
	s.normalZ = rsqrt(1 + dot(slope, slope));
	float3 rel = s.xyz - FrameBuffer::CameraPosAdjust[0].xyz;
	float4 clip = mul(FrameBuffer::CameraViewProj[0], float4(rel, 1));
	if (clip.w <= 0 || clip.z < 0 || clip.z >= clip.w || any(abs(clip.xy) >= clip.w))
		return 5;
	float2 uv = clip.xy / clip.w * float2(.5, -.5) + .5;
	int2 pixel = int2(uv * ViewSize);
	if (any(pixel < 1) || any(pixel >= int2(ViewSize) - 1))
		return 5;
	if (DepthReady != 0) {
		float d = SceneZ.Load(int3(pixel, 0));
		float2 ndc = ((float2(pixel) + .5) / ViewSize - .5) * float2(2, -2);
		float4 actual = mul(FrameBuffer::CameraViewProjInverse[0], float4(ndc, d, 1));
		if (d >= 1 || d <= 0 || abs(actual.w) < 1e-8 || !all(isfinite(actual)) || distance(actual.xyz / actual.w, rel) > max(8.0, length(rel) * .006))
			return 6;
	}
	s.centrePixels = length((uv - .5) * ViewSize);
	if (s.normalZ < MinNormal)
		return 7;
	s.cover = climate(s.xyz, s.normalZ, length(rel));
	if (DepthReady == 0 || AlbedoReady == 0)
		return 8;
	// Keep baked snow and unreliable climate data separate from strong matches.
	float3 rgb = Albedo10.Load(int3(pixel, 0)).rgb;
	s.lightness = dot(rgb, float3(.2126, .7152, .0722));
	float peak = max(rgb.r, max(rgb.g, rgb.b));
	float chroma = peak - min(rgb.r, min(rgb.g, rgb.b));
	if (s.lightness < AlbedoGate || chroma > peak * .32)
		return 9;
	// Bright neutral material on a snowy pitch can outscore the terrain-oriented slope model.
	// Retain a minimum climate signal even for likely authored snow.
	bool brightPitch = s.lightness >= .56 && chroma <= peak * .18 && s.normalZ >= .48 && s.normalZ < .78 && s.cover >= max(.12, SnowGate * .60);
	if (!(s.cover >= SnowGate) && !brightPitch)
		return 8;
	bool edge = dropAt(z, p + int2(4, 0)) || dropAt(z, p - int2(4, 0)) || dropAt(z, p + int2(0, 4)) || dropAt(z, p - int2(0, 4));
	return edge ? 11 : 10;
}
[numthreads(8, 8, 1)] void SurveyCS(uint3 tid : SV_DispatchThreadID) {
	Sample10 s = (Sample10)0;
	s.cover = -1;
	s.lightness = -1;
	uint category = inspect10(int2(tid.xy) - 64, s);
	s.kind = category;
	// Wind is sampled independently of snow classification. Keep the unmodified
	// survey position for acquisition even when visualising a lower ground layer.
	[branch] if (category >= 3 && category != 4 && (Display >= 4 || Padding > 0))
	{
		float3 pos = s.xyz;
		bool usable = true;
		if (Display == 5) {
			float terrain = pos.z - s.rise;
			float2 uv = .5 + (pos.xy - Centre) * float2(.5, -.5) / HalfWidth;
			uint2 dim;
			Solid.GetDimensions(dim.x, dim.y);
			float surface;
			bool have = all(dim > 0) && STHeight(Solid, uv, dim, surface);
			// Use the local collision layer for the raised blanket below an overhang.
			pos.z = have && abs(surface - terrain) < 48 ? surface : terrain;
			// The terrain layer is a fallback when the height cap also contains the roof.
			usable = validZ(terrain);
		}
		if (usable) {
			float3 raw = SSPPSampleWindField(pos + float3(0, 0, Display == 5 ? 32 : 36));
			STAir w = STWind(Roof, Centre, HalfWidth, pos, raw, WindParams);
			s.windZ = pos.z;
			s.zone = w.zone;
			s.rawSpeed = all(isfinite(raw)) ? length(raw.xy) : 0;
			s.localSpeed = length(w.flow.xy);
		}
	}
	Result[tid.y * 128 + tid.x] = s;
}
#else
struct Vertex10
{
	float4 position: SV_POSITION;
	float2 coord: TEXCOORD0;
	nointerpolation uint kind: TEXCOORD1;
};
#	if defined(SURVEY_VS)
#		include "SnowDeformation/TransportState.hlsli"
StructuredBuffer<SnowNode> Nodes : register(t1);
StructuredBuffer<Sample10> SurveyData : register(t0);
Vertex10 SurveyVS(uint id : SV_VertexID)
{
	Vertex10 o = (Vertex10)0;
	Sample10 s = (Sample10)0;
	o.position = float4(0, 0, -1, 1);
	[branch] if (Display >= 6)
	{
		SnowNode node = Nodes[id / 6u];
		bool gap = node.surfaceZ <= -90000;
		if (gap && (Display != 11 || node.reason < 2 || node.ground <= -90000))
			return o;
		float value = Display == 6 ? -node.loss : Display == 7 ? node.gain :
		                                                         node.delta;
		float scale = Display == 8 ? 18.0 : .28;
		s.xyz = float3(float2(node.cell) * 32, node.surfaceZ);
		s.zone = abs(value) < scale * .01 ? 10u : (value < 0 ? 11u : 12u);
		s.zone += 3u * uint(saturate(abs(value) / scale) * 4);
		if (Display == 9)
			s.zone = node.edge > .05 ? 25u : node.edge < -.05 ? 26u :
			                                                    10u;
		if (Display == 10)
			s.zone = node.slump > .001 ? 27u : 10u;
		if (Display == 11) {
			if (gap)
				s.xyz.z = node.ground + 32;
			s.zone = !gap ? (node.links == 0 ? 28u : 10u) : node.reason == 6                   ? 29u :
			                                            node.reason == 7                       ? 26u :
			                                            (node.reason == 5 || node.reason == 8) ? 25u :
			                                            node.reason == 4                       ? 30u :
			                                                                                     31u;
		}
		if (Display == 12)
			s.zone = node.roundedIn > .001 ? 32u : 10u;
		if (Display == 14)
			s.zone = node.limitChange < -.01 ? 32u : node.shelter > .01 ? 26u :
			                                     node.limitChange > .01 ? 25u :
			                                                              10u;
		if (Display == 13) {
			float full = abs(Padding);
			s.zone = node.delta > node.limit + .1 ? 31u : node.limit < .4 * full ? 25u :
			                                          node.limit + .01 < full    ? 32u :
			                                                                       10u;
		}
	}
	else
	{
		s = SurveyData[id / 6u];
		if (Display >= 4) {
			if (!s.zone)
				return o;
			s.xyz.z = s.windZ;
		} else if (s.kind < 7 || (Display == 2 && s.kind < 10) || (Display == 3 && s.kind != 11))
			return o;
	}
	const float2 corners[6] = { float2(-1, -1), float2(1, -1), float2(-1, 1), float2(-1, 1), float2(1, -1), float2(1, 1) };
	o.coord = corners[id % 6u];
	o.kind = Display >= 4 ? 20u + s.zone : s.kind;
	float3 rel = s.xyz - FrameBuffer::CameraPosAdjust[0].xyz;
	rel.z += Display >= 4 ? 7 : 2;
	o.position = mul(FrameBuffer::CameraViewProj[0], float4(rel, 1));
	o.position.xy += o.coord * (2 * MarkerSize / ViewSize) * o.position.w;
	return o;
}
#	else
float4 SurveyPS(Vertex10 i) : SV_TARGET
{
	float r = length(i.coord);
	if (r > 1)
		discard;
	float3 colour = i.kind == 11 ? float3(.02, .84, 1) : i.kind == 10 ? float3(.06, 1, .18) :
	                                                 i.kind == 9      ? float3(1, .19, .035) :
	                                                 i.kind == 8      ? float3(1, .72, .02) :
	                                                                    float3(.85, .06, .95);
	if (i.kind >= 21)
		colour = i.kind == 21 ? float3(.08, 1, .15) : i.kind == 22 ? float3(.04, .18, 1) :
		                                          i.kind == 23     ? float3(.88, .04, 1) :
		                                          i.kind == 24     ? float3(1, .95, .03) :
		                                          i.kind == 25     ? float3(1, .22, .025) :
		                                          i.kind == 26     ? float3(.02, .95, 1) :
		                                                             float3(.43, .43, .43);
	if (i.kind >= 30) {
		uint k = i.kind - 30;
		float brightness = .32 + .17 * (k / 3);
		colour = (k % 3 == 0) ? .18.xxx : brightness * ((k % 3 == 1) ? float3(1, .14, .02) : float3(.02, .85, 1));
	}
	if (i.kind == 45)
		colour = float3(1, .71, .04);
	if (i.kind == 46)
		colour = float3(.68, .14, 1);
	if (i.kind == 47)
		colour = float3(.1, 1, .25);
	if (i.kind == 48)
		colour = float3(1, .015, .04);
	if (i.kind == 49)
		colour = float3(.02, .24, 1);
	if (i.kind == 50)
		colour = float3(1, .25, .02);
	if (i.kind == 51)
		colour = float3(1, .08, .61);
	if (i.kind == 52)
		colour = float3(.01, .89, 1);
	return float4(r > .78 ? .012.xxx : colour, .96);
}
#	endif
#endif
