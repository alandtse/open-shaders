#include "Common/FrameBuffer.hlsli"
#include "Common/FreshSnow.hlsli"
#include "Common/Math.hlsli"
#include "Common/SnowTransportLayout.hlsli"
#include "Common/VR.hlsli"
static const uint MaxSurveyFires = 8u;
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
	float AlbedoGate, SnowGate, FreshSnowReach, Reserved1;
	float StrideTexels, AlbedoReady, FadeStart, FadeEnd;
	uint FireCount;
	float FireStrength, FireScale, Padding;
	float4 Fires[MaxSurveyFires];
};
struct SurveySample
{
	float3 xyz;
	uint kind;
};
static const int SurveyWidth = 128;
static const int EdgeTap = 4;
static const float MissingSlopePenalty = 1e6;
static const float DropTexels = 7.0;
static const float DepthTolerance = 8.0;
static const float RelativeDepthTolerance = .006;
static const float MinNormalRange = .001;
static const float MinFireRadius = .01;
static const float MaxChroma = .32;
static const float BrightSnow = .56;
static const float BrightChroma = .18;
static const float2 RoofPitch = float2(.48, .78);
static const float MinRoofCover = .12;
static const float RoofGateScale = .60;
static const float3 SurveyLuma = float3(.2126, .7152, .0722);
static const float ClimateUnavailable = -1.0;
static const float MinBlendRange = 1.0;
static const float MinFadeSpan = 1.0;
static const float MeltCoreFractionSq = .25;
static const float WaterSubmergeMargin = 1.0;
static const int ScreenEdgeMargin = 1;

static const uint Outside = 0, NoRoof = 1, NoLand = 2, TerrainHit = 3, Submerged = 4;
static const uint OffScreen = 5, DepthMismatch = 6, Steep = 7, Uncertain = 8;
static const uint NotSnow = 9, SnowPatch = 10, SnowLip = 11;

Texture2D<float> Roof : register(t0);
Texture2D<float> Land : register(t1);
Texture2D<float> Water : register(t2);
Texture2D<float> SnowMap : register(t3);
Texture2D<float> SceneZ : register(t4);
Texture2D<float4> SurfaceAlbedo : register(t5);
SamplerState SurveySampler : register(s0);
RWStructuredBuffer<SurveySample> Result : register(u0);

bool validZ(float z) { return isfinite(z) && z > STHeightFloor; }
float sampleRoof(int2 p) { return Roof.Load(int3(p, 0)); }
float slopeMagnitude(float z, float a, float b)
{
	// A steep drop on one side should not make the entire eave a vertical wall.
	return min(validZ(a) ? abs(z - a) : MissingSlopePenalty, validZ(b) ? abs(z - b) : MissingSlopePenalty) / Texel;
}
bool dropAt(float z, int2 p)
{
	float h = sampleRoof(p);
	return validZ(h) && z - h > max(STMinDrop, Texel * DropTexels);
}
float climate(float3 w, float nz, float dist)
{
	if (ClimateReady == 0)
		return ClimateUnavailable;
	float mapZ = SnowMap.SampleLevel(SurveySampler, w.xy * MapScale + MapOffset, 0);
	float blend = max(BlendRange, MinBlendRange);
	float regional = (w.z + AltitudeBias + (mapZ - .5) * MapRange) / blend;
	float weather = FreshSnow::Hold(regional, FreshSnowReach, blend) * Accumulation * max(MinAngle, nz) * (1 - smoothstep(FadeStart, max(FadeEnd, FadeStart + MinFadeSpan), dist));
	float cover = saturate(max(regional, weather)) * smoothstep(MinAngle, max(MinAngle + MinNormalRange, MaxAngle), nz);
	float melt = 0;
	[loop] for (uint i = 0; i < min(MaxSurveyFires, FireCount); i++)
	{
		float r = max(MinFireRadius, Fires[i].w * FireScale);
		float3 delta = w - Fires[i].xyz;
		melt = max(melt, 1 - smoothstep(MeltCoreFractionSq * r * r, r * r, dot(delta, delta)));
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
	if (any(p < EdgeTap) || any(p >= dim - EdgeTap))
		return Outside;
	float z = sampleRoof(p);
	if (!validZ(z))
		return NoRoof;
	float2 xy = Centre + (float2(p) + .5 - dim * .5) * float2(Texel, -Texel);
	s.xyz = float3(xy, z);
	float land = Land.Load(int3(p, 0));
	if (!validZ(land))
		return NoLand;
	float rise = z - land;
	if (rise < MinRise)
		return TerrainHit;
	if (WaterReady != 0) {
		float2 uv = .5 + (xy - WaterCentre) * float2(.5, -.5) / WaterHalf;
		if (all(uv >= 0) && all(uv < 1)) {
			uint ww, wh;
			Water.GetDimensions(ww, wh);
			float waterZ = Water.Load(int3(int2(uv * float2(ww, wh)), 0));
			if (validZ(waterZ) && z <= waterZ + WaterSubmergeMargin)
				return Submerged;
		}
	}
	float2 slope = float2(slopeMagnitude(z, sampleRoof(p - int2(1, 0)), sampleRoof(p + int2(1, 0))),
		slopeMagnitude(z, sampleRoof(p - int2(0, 1)), sampleRoof(p + int2(0, 1))));
	float normalZ = rsqrt(1 + dot(slope, slope));
	float3 rel = s.xyz - FrameBuffer::CameraPosAdjust[0].xyz;
	float4 clip = mul(FrameBuffer::CameraViewProj[0], float4(rel, 1));
	if (clip.w <= 0 || clip.z < 0 || clip.z >= clip.w || any(abs(clip.xy) >= clip.w))
		return OffScreen;
	float2 uv = clip.xy / clip.w * float2(.5, -.5) + .5;
	float2 eyeSize = Stereo::ConvertToStereoUV(float2(1, 1), 0) * ViewSize;
	int2 pixel = int2(Stereo::ConvertToStereoUV(uv, 0) * ViewSize);
	if (any(pixel < ScreenEdgeMargin) || any(pixel >= int2(eyeSize) - ScreenEdgeMargin))
		return OffScreen;
	if (DepthReady != 0) {
		float d = SceneZ.Load(int3(pixel, 0));
		float2 ndc = ((float2(pixel) + .5) / eyeSize - .5) * float2(2, -2);
		float4 actual = mul(FrameBuffer::CameraViewProjInverse[0], float4(ndc, d, 1));
		if (d >= 1 || d <= 0 || abs(actual.w) < EPSILON_DIVISION_FINE || !all(isfinite(actual)) ||
			distance(actual.xyz / actual.w, rel) > max(DepthTolerance, length(rel) * RelativeDepthTolerance))
			return DepthMismatch;
	}
	if (normalZ < MinNormal)
		return Steep;
	float cover = climate(s.xyz, normalZ, length(rel));
	if (DepthReady == 0 || AlbedoReady == 0)
		return Uncertain;
	// Keep baked snow and unreliable climate data separate from strong matches.
	float3 rgb = SurfaceAlbedo.Load(int3(pixel, 0)).rgb;
	float lightness = dot(rgb, SurveyLuma);
	float peak = max(rgb.r, max(rgb.g, rgb.b));
	float chroma = peak - min(rgb.r, min(rgb.g, rgb.b));
	if (lightness < AlbedoGate || chroma > peak * MaxChroma)
		return NotSnow;
	// Bright neutral material on a snowy pitch can outscore the terrain-oriented slope model.
	// Retain a minimum climate signal even for likely authored snow.
	bool brightPitch = lightness >= BrightSnow && chroma <= peak * BrightChroma &&
	                   normalZ >= RoofPitch.x && normalZ < RoofPitch.y && cover >= max(MinRoofCover, SnowGate * RoofGateScale);
	if (!(cover >= SnowGate) && !brightPitch)
		return Uncertain;
	bool edge = dropAt(z, p + int2(EdgeTap, 0)) || dropAt(z, p - int2(EdgeTap, 0)) || dropAt(z, p + int2(0, EdgeTap)) || dropAt(z, p - int2(0, EdgeTap));
	return edge ? SnowLip : SnowPatch;
}
[numthreads(8, 8, 1)] void SurveyCS(uint3 tid : SV_DispatchThreadID) {
	SurveySample s = (SurveySample)0;
	uint category = classifySurface(int2(tid.xy) - SurveyWidth / 2, s);
	s.kind = category;
	Result[tid.y * SurveyWidth + tid.x] = s;
}
