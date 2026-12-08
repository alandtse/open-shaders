// Radiance Cascades' world probes read along a reflection direction. They stand in for the cubemap
// where the screen ray has nothing to show (a miss, an off-screen or untrusted hit, or a surface too
// rough to trace): unlike the cubemap they are local, lit by the GI and occluded, so a covered
// walkway does not reflect open sky. Each probe is an ambient cube, already a wide lobe, which suits
// the rough and missed directions it serves.
//
// Interior layer: the world cache's camera-following clipmap (run indoors and out). Where it runs it
// covers every direction, faded out toward the clipmap's edge. The far layer fills what the fade
// leaves when it carries the sky (FarSky > 0); otherwise the rest stays with the cubemap.
// Mirrors InteriorRadiance in RadianceCascades/CascadeCS.hlsl, the probe info packing in
// RadianceCascades/Interior.hlsli and FarLightMS in RadianceCascades/FarLayer.hlsli, and the
// constants they use.

#ifndef RR_PROBES_HLSLI
#define RR_PROBES_HLSLI

#include "Common/ColorManagement.hlsli"
#include "RadianceReflections/Common.hlsli"

Texture3D<float3> InteriorPX : register(t4);
Texture3D<float3> InteriorNX : register(t5);
Texture3D<float3> InteriorPY : register(t6);
Texture3D<float3> InteriorNY : register(t7);
Texture3D<float3> InteriorPZ : register(t8);
Texture3D<float3> InteriorNZ : register(t9);
Texture3D<uint4> InteriorInfo : register(t10);  // xyz: reaches +X -X, +Y -Y, +Z -Z as halves; w: validity and relocation
Texture3D<float3> FarRadiance : register(t11);  // six ambient-cube faces stacked along z
Texture2D<float4> RcLight : register(t12);      // RC's full-res composite: rgb irradiance / pi (linear), a AO
SamplerState samplerLinearWrap : register(s2);

static const uint kProbeInterior = 1;
static const uint kProbeFar = 2;
static const uint kProbeRcLight = 4;

static const uint kInteriorProbeDim = 32;                                      // Mirrors kProbeDim in RadianceCascades/Interior.hlsli.
static const float kInteriorProbeSpacing = 64.0;                               // Mirrors kProbeSpacing there.
static const float kProbeOffsetScale = 127.0 / (0.5 * kInteriorProbeSpacing);  // Mirrors kOffsetScale there.
static const float kHiddenProbeWeight = 0.05;                                  // Mirrors CascadeCS.hlsl.

// Mirrors UnpackProbeState in RadianceCascades/Interior.hlsli.
void UnpackInteriorProbe(uint packed, out float valid, out float3 relocation)
{
	valid = (packed & 0xFFu) / 255.0;
	relocation = (float3)((int3)(packed.xxx << uint3(16, 8, 0)) >> 24) / kProbeOffsetScale;
}

// Mirrors InteriorClipmapFade in RadianceCascades/Interior.hlsli.
float InteriorFade(float3 positionWS)
{
	const float3 d = abs(positionWS);
	const float halfSpan = kInteriorProbeSpacing * kInteriorProbeDim * 0.5;
	return saturate((halfSpan - 2.0 * kInteriorProbeSpacing - max(d.x, max(d.y, d.z))) / (2.0 * kInteriorProbeSpacing));
}

float3 InteriorFace(int3 t, float3 dWS)
{
	const float3 w = dWS * dWS;
	const int4 at = int4(t, 0);
	float3 L = w.x * (dWS.x >= 0 ? InteriorPX.Load(at) : InteriorNX.Load(at));
	L += w.y * (dWS.y >= 0 ? InteriorPY.Load(at) : InteriorNY.Load(at));
	L += w.z * (dWS.z >= 0 ? InteriorPZ.Load(at) : InteriorNZ.Load(at));
	return L;
}

// One of the eight probes round a lookup point: its clipmap texel, its relocated absolute position,
// its validity and its reach box, and its weight. The weight mirrors InteriorRadiance: trilinear, less
// for probes behind the surface's plane, and mostly dropped when the point lies outside the probe's
// reach box (a wall stands between them).
struct InteriorCorner
{
	int3 t;
	float3 probeAbs;
	float valid;
	float3 reachPos;
	float3 reachNeg;
	float weight;
};

InteriorCorner LoadInteriorCorner(int3 base, uint corner, float3 f, float3 offsetAbs, float3 surfaceAbs, float3 nWS)
{
	InteriorCorner c;
	const int3 o = int3(corner & 1, (corner >> 1) & 1, corner >> 2);
	const int3 wi = base + o;
	c.t = wi & (int)(kInteriorProbeDim - 1);
	const uint4 info = InteriorInfo.Load(int4(c.t, 0));
	float3 relocation;
	UnpackInteriorProbe(info.w, c.valid, relocation);
	c.probeAbs = (wi + 0.5) * kInteriorProbeSpacing + relocation;
	c.reachPos = f16tof32(info.xyz & 0xFFFF);
	c.reachNeg = f16tof32(info.xyz >> 16);
	const float3 tri = lerp(1.0 - f, f, (float3)o);
	const float side = saturate(dot(c.probeAbs - surfaceAbs, nWS) / (0.5 * kInteriorProbeSpacing) + 0.5);
	const float3 v = offsetAbs - c.probeAbs;
	const float3 reach = v >= 0 ? c.reachPos : c.reachNeg;
	const float3 inside = saturate(1.0 - (abs(v) - reach) / (0.5 * kInteriorProbeSpacing));
	const float visible = max(inside.x * inside.y * inside.z, kHiddenProbeWeight);
	c.weight = tri.x * tri.y * tri.z * side * side * visible * visible;
	return c;
}

// Interior-layer radiance along dWS (rgb) and the share it covers (a, the clipmap fade), read half a
// probe spacing in front of surfaceWS so walls do not pull in probes from their far side.
float4 InteriorProbeLight(float3 surfaceWS, float3 nWS, float3 dWS)
{
	const float3 offsetWS = surfaceWS + nWS * kInteriorProbeSpacing * 0.5;
	const float fade = InteriorFade(offsetWS);
	if (fade <= 0)
		return 0;
	const float3 surfaceAbs = surfaceWS + FrameBuffer::CameraPosAdjust[0].xyz;
	const float3 offsetAbs = offsetWS + FrameBuffer::CameraPosAdjust[0].xyz;
	const float3 grid = offsetAbs / kInteriorProbeSpacing - 0.5;
	const int3 base = (int3)floor(grid);
	const float3 f = grid - base;
	float3 sum = 0;
	float validSum = 0;
	float weightSum = 0;
	[unroll] for (uint corner = 0; corner < 8; ++corner)
	{
		const InteriorCorner c = LoadInteriorCorner(base, corner, f, offsetAbs, surfaceAbs, nWS);
		sum += c.weight * InteriorFace(c.t, dWS);
		validSum += c.weight * c.valid;
		weightSum += c.weight;
	}
	const float norm = weightSum > 1e-6 ? 1.0 / max(validSum, 0.125 * weightSum) : 0.0;
	// Invalid or barely visible probes must not claim the entire fallback.
	const float coverage = fade * saturate(validSum);
	return float4(sum * norm * InteriorStrength * coverage, coverage);
}

// How far along dWS from surfaceWS the space stays open, up to maxDist: each of the eight probes round
// the start knows how far it sees along each axis (its reach box), so the ray's exit from each box,
// blended with the probes' lookup weights, says where it would meet a wall. Reading the probes there
// instead of at the surface gives the fallback parallax: a probe beside the wall the ray is heading
// for sees that wall up close, where one at the surface averages it with everything else in that
// direction. The blend keeps the distance continuous as the surface or camera moves.
float ProbeOpenDistance(float3 surfaceWS, float3 nWS, float3 dWS, float maxDist)
{
	const float3 offsetWS = surfaceWS + nWS * kInteriorProbeSpacing * 0.5;
	if (InteriorFade(offsetWS) <= 0)
		return 0;
	const float3 surfaceAbs = surfaceWS + FrameBuffer::CameraPosAdjust[0].xyz;
	const float3 offsetAbs = offsetWS + FrameBuffer::CameraPosAdjust[0].xyz;
	const float3 grid = offsetAbs / kInteriorProbeSpacing - 0.5;
	const int3 base = (int3)floor(grid);
	const float3 f = grid - base;
	const float3 rcpD = 1.0 / (abs(dWS) + 1e-6);
	float distSum = 0;
	float weightSum = 0;
	[unroll] for (uint corner = 0; corner < 8; ++corner)
	{
		const InteriorCorner c = LoadInteriorCorner(base, corner, f, offsetAbs, surfaceAbs, nWS);
		// Distance from the start to the box face the ray leaves through, per axis.
		const float3 toFace = (dWS >= 0 ? c.probeAbs + c.reachPos - offsetAbs : offsetAbs - (c.probeAbs - c.reachNeg)) * rcpD;
		const float w = c.weight * c.valid;
		distSum += w * max(min(toFace.x, min(toFace.y, toFace.z)), 0);
		weightSum += w;
	}
	// Stop half a spacing short of the wall, so the read stays on the open side of it.
	const float open = weightSum > 1e-6 ? distSum / weightSum - 0.5 * kInteriorProbeSpacing : 0;
	return clamp(open, 0, maxDist);
}

Texture2D<float> FarZenithDepth : register(t16);
float3 SkyVolumeSize() { return max(SharedData::skylightingSettings.ProbeArrayWorldSize, 10000.0) * float3(1, 1, 0.5); }
#include "RadianceCascades/FarLayer.hlsli"

// World-probe light reflected along view-space direction R at view-space position P with normal N:
// rgb radiance premultiplied by a, the share of the direction the probes cover. The rest is left
// to the cubemap. With march, the probes are read where the ray stays open (ProbeOpenDistance)
// rather than at the surface; rough surfaces skip it, their wide lobe gains nothing from parallax.
float4 ProbeReflection(float3 P, float3 N, float3 R, bool march, bool useFar)
{
	if (ProbeFlags == 0)
		return 0;
	float3 positionWS = FrameBuffer::ViewToWorld(P);
	const float3 nWS = normalize(FrameBuffer::ViewToWorld(N, false));
	const float3 dWS = normalize(FrameBuffer::ViewToWorld(R, false));
	[branch] if (march && (ProbeFlags & kProbeInterior))
		positionWS += dWS * ProbeOpenDistance(positionWS, nWS, dWS, MaxDistance);
	float4 L = 0;
	[branch] if (ProbeFlags & kProbeInterior)
		L = InteriorProbeLight(positionWS, nWS, dWS);
	[branch] if (useFar && (ProbeFlags & kProbeFar) && L.a < 1)
	{
		L.rgb += (1 - L.a) * FarLightMS(positionWS, nWS, dWS);
		L.a = lerp(L.a, 1.0, saturate(FarSky));
	}
	return L;
}

// Rough reflection from Radiance Cascades' resolved GI at work uv: rgb the bounced light (irradiance
// over pi is the radiance of a uniform hemisphere, which is what a lobe this wide sees), a the weight
// left for the cubemap, RC's AO, the way RC scales the game's ambient for diffuse. Stable where the
// world probes are not: RC's screen cascades and temporal resolve carry it, while the probes' surface
// cache ages out whatever has left the screen.
float4 RcRoughReflection(float2 uv)
{
	const float4 rc = RcLight.SampleLevel(samplerLinearClamp, uv * FullUVScale, 0);
	return float4(max(rc.rgb, 0), saturate(rc.a));
}

#endif
