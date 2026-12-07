// Shared constants and helpers for Radiance Reflections. Tracing runs on a half-resolution grid
// ("work pixels"); the upsample brings the result back to full resolution for the composite.

#ifndef RR_COMMON_HLSLI
#define RR_COMMON_HLSLI

#include "Common/Math.hlsli"
#include "Common/FrameBuffer.hlsli"
#include "Common/SharedData.hlsli"

cbuffer RRPerPass : register(b1)
{
	float2 NDCToViewMul;
	float2 NDCToViewAdd;

	uint2 WorkSize;      // half-resolution grid in use this frame (dynamic resolution applied)
	float2 RcpWorkSize;

	float2 FullUVScale;     // work uv -> uv in the full-resolution engine targets
	float2 RcpTextureSize;  // 1 / allocated size of the work-grid textures; WorkSize may cover only part of them

	float MaxDistance;      // longest reflection ray, game units
	uint StepCount;         // maximum closest-depth pyramid steps per ray
	float Thickness;        // assumed depth of surfaces seen on screen, game units
	float RoughnessCutoff;  // surfaces rougher than this are not traced

	float EdgeFade;   // share of the screen, from each border, over which hits fade out
	float Strength;           // multiplier on the traced reflection
	float OcclusionStrength;  // how much back-facing hits darken the cubemap, 0..1
	uint PrevSceneValid;      // 1 when last frame's composited scene was captured (CaptureCS)

	float HistoryWeight;  // caps accumulated frames at 1 / (1 - HistoryWeight); 0 disables history
	uint FrameIndex;
	uint SpatialStep;     // pixel step of this a-trous pass
	uint ProbeFlags;      // Radiance Cascades world probes bound: 1 interior layer, 2 far layer (Probes.hlsli)

	uint3 FarDims;           // far layer cells per axis
	float FarSky;            // sky weight in the far layer
	float InteriorStrength;  // multiplier on interior-layer light, as Radiance Cascades applies it
	uint FarZenithEnabled;
	uint TerrainFlags;
	float TerrainDistance;
	float TerrainRoughness;
	float TerrainStrength;
	uint TerrainSteps;
	float FarBounce;
	int2 AlbedoOrigin;
	uint2 FullSize;
	float3 CaptureDelta;
	float CapturePadding;
};

SamplerState samplerPointClamp : register(s0);
SamplerState samplerLinearClamp : register(s1);

// Work-grid uv to the uv of the (possibly larger) allocated texture.
float2 WorkToTexUV(float2 uv)
{
	return uv * (float2)WorkSize * RcpTextureSize;
}

// Work uv of camera-relative view position p on last frame's screen.
float2 ViewToPrevUV(float3 p)
{
	const float3 prevWS = FrameBuffer::ViewToWorld(p) + FrameBuffer::CameraPosAdjust[0].xyz - FrameBuffer::CameraPreviousPosAdjust[0].xyz;
	const float4 clip = mul(FrameBuffer::CameraPreviousViewProjUnjittered[0], float4(prevWS, 1));
	return clip.xy / clip.w * float2(0.5, -0.5) + 0.5;
}

// How far a glossy reflection has spread at this pixel, 0 (at contact: keep it sharp) to 1 (as
// wide as its roughness allows): the reflection cone's footprint on screen, in work pixels, over
// three pixels. hitT 0 means no hit, which counts as fully spread.
float ContactSpread(float hitT, float roughness, float viewZ)
{
	if (hitT <= 0)
		return 1;
	const float footprint = hitT * roughness * roughness * WorkSize.y / (abs(NDCToViewMul.y) * max(viewZ, 1.0));
	return saturate(footprint / 3.0);
}

static const float kMirrorRoughness = 0.05;  // below this a pixel traces the mirror direction and reuses no neighbour rays
static const uint kHiZMips = 7;
static const float kSkipRoughness = 2.0;

float GgxD(float alpha2, float NdotH)
{
	const float d = NdotH * NdotH * (alpha2 - 1.0) + 1.0;
	return alpha2 / (Math::PI * d * d);
}

float SmithG1(float alpha2, float NdotX)
{
	return 2.0 * NdotX / (NdotX + sqrt(alpha2 + (1.0 - alpha2) * NdotX * NdotX));
}

float VndfReflectionPdf(float alpha2, float NdotV, float NdotH)
{
	return GgxD(alpha2, NdotH) * SmithG1(alpha2, NdotV) / (4.0 * NdotV);
}

float SpecularLobe(float alpha2, float NdotV, float NdotL, float NdotH)
{
	const float g2 = 2.0 * NdotL * NdotV / (NdotV * sqrt(alpha2 + (1.0 - alpha2) * NdotL * NdotL) + NdotL * sqrt(alpha2 + (1.0 - alpha2) * NdotV * NdotV));
	return GgxD(alpha2, NdotH) * g2 / (4.0 * NdotV);
}

float3 ViewToScreen(float3 p)
{
	const float4 clip = mul(FrameBuffer::CameraProj[0], float4(p, 1));
	return float3(clip.xy / clip.w * float2(0.5, -0.5) + 0.5, FrameBuffer::ToStandardClipZ(clip) / clip.w);
}

float3 ScreenToView(float3 s)
{
	const float4 clip = mul(FrameBuffer::CameraProjInverse[0], float4(s.xy * float2(2, -2) + float2(-1, 1), (FrameBuffer::IsReverseProjection() ? 1.0 - s.z : s.z), 1));
	return clip.xyz / clip.w;
}

float3 UVToViewPosition(float2 uv, float viewZ)
{
	return float3((NDCToViewMul * uv + NDCToViewAdd) * viewZ, viewZ);
}

float2 ViewPositionToUV(float3 p)
{
	return (p.xy / p.z - NDCToViewAdd) / NDCToViewMul;
}

// Terrain trace and reprojection must use the same ray bias and direction.
float3 TerrainRayOriginMS(float3 P, float3 N)
{
	return FrameBuffer::ViewToWorld(P) + normalize(FrameBuffer::ViewToWorld(N, false)) * 8.0;
}

float3 TerrainRayDirectionWS(float3 R)
{
	return normalize(FrameBuffer::ViewToWorld(R, false));
}

// Source history is R32G32_FLOAT. Non-terrain sources keep their original (kind, distance).
// Terrain uses the integer part of x for kind 3 and its fractional part for signed world X;
// y is signed world Y. Both coordinates are rounded to one game unit. All 21 bits of X
// fit exactly in a float in [3,4), and signed Y is exactly representable too.
// Out-of-range coordinates keep kind 3 but mark the history invalid; never wrap or clamp.
static const float kTerrainCoordOffset = 1048576.0;
static const float kTerrainCoordRange = 2097152.0;

uint ReflectionSourceKind(float2 source)
{
	return (uint)floor(source.x);
}

float2 EncodeTerrainSource(float2 worldXY)
{
	const float2 q = round(worldXY);
	if (!all(abs(q) <= kTerrainCoordOffset) || any(q >= kTerrainCoordOffset))
		return float2(3.0, kTerrainCoordOffset);
	return float2(3.0 + (q.x + kTerrainCoordOffset) / kTerrainCoordRange, q.y);
}

bool DecodeTerrainSource(float2 source, out float2 worldXY)
{
	worldXY = float2(round(frac(source.x) * kTerrainCoordRange) - kTerrainCoordOffset, source.y);
	return ReflectionSourceKind(source) == 3u && all(worldXY >= -kTerrainCoordOffset) && all(worldXY < kTerrainCoordOffset);
}

#endif
