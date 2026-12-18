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
	float AlbedoGate, SnowGate, Reserved0, Reserved1;
	float StrideTexels, AlbedoReady, FadeStart, FadeEnd;
	uint FireCount;
	float FireStrength, FireScale, Padding;
	float4 Fires[8];
};
struct SurveySample
{
	float3 xyz;
	uint kind;
};
// 0 outside, 1 no overhead, 2 no LAND reference, 3 terrain, 4 water,
// 5 off screen, 6 depth mismatch, 7 unsupported slope, 8 uncertain,
// 9 dark/chromatic, 10 snow candidate, 11 snow candidate at drop.
Texture2D<float> Roof : register(t0);
Texture2D<float> Land : register(t1);
Texture2D<float> Water : register(t2);
Texture2D<float> SnowMap : register(t3);
Texture2D<float> SceneZ : register(t4);
Texture2D<float4> SurfaceAlbedo : register(t5);
SamplerState SurveySampler : register(s0);
RWStructuredBuffer<SurveySample> Result : register(u0);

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
	float mapZ = SnowMap.SampleLevel(SurveySampler, w.xy * MapScale + MapOffset, 0);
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
uint classifySurface(int2 cell, inout SurveySample s)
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
	float rise = z - land;
	if (rise < MinRise)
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
	float normalZ = rsqrt(1 + dot(slope, slope));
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
	if (normalZ < MinNormal)
		return 7;
	float cover = climate(s.xyz, normalZ, length(rel));
	if (DepthReady == 0 || AlbedoReady == 0)
		return 8;
	// Keep baked snow and unreliable climate data separate from strong matches.
	float3 rgb = SurfaceAlbedo.Load(int3(pixel, 0)).rgb;
	float lightness = dot(rgb, float3(.2126, .7152, .0722));
	float peak = max(rgb.r, max(rgb.g, rgb.b));
	float chroma = peak - min(rgb.r, min(rgb.g, rgb.b));
	if (lightness < AlbedoGate || chroma > peak * .32)
		return 9;
	// Bright neutral material on a snowy pitch can outscore the terrain-oriented slope model.
	// Retain a minimum climate signal even for likely authored snow.
	bool brightPitch = lightness >= .56 && chroma <= peak * .18 && normalZ >= .48 && normalZ < .78 && cover >= max(.12, SnowGate * .60);
	if (!(cover >= SnowGate) && !brightPitch)
		return 8;
	bool edge = dropAt(z, p + int2(4, 0)) || dropAt(z, p - int2(4, 0)) || dropAt(z, p + int2(0, 4)) || dropAt(z, p - int2(0, 4));
	return edge ? 11 : 10;
}
[numthreads(8, 8, 1)] void SurveyCS(uint3 tid : SV_DispatchThreadID) {
	SurveySample s = (SurveySample)0;
	uint category = classifySurface(int2(tid.xy) - 64, s);
	s.kind = category;
	Result[tid.y * 128 + tid.x] = s;
}
