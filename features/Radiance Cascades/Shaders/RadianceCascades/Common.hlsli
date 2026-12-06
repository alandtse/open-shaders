// Shared constants and helpers for the radiance cascades near layer.
// All cascade work happens on a half-resolution grid ("work pixels").

#ifndef RC_COMMON_HLSLI
#define RC_COMMON_HLSLI

#include "Common/Math.hlsli"
#include "Common/SharedData.hlsli"

cbuffer RCPerPass : register(b1)
{
	float2 NDCToViewMul;
	float2 NDCToViewAdd;

	uint2 WorkSize;      // half-resolution grid in use this frame (dynamic resolution applied)
	float2 RcpWorkSize;

	float2 FullUVScale;  // work uv -> uv in the full-resolution engine targets
	uint CascadeIndex;
	uint CascadeCount;

	uint ProbeSpacing;   // work pixels between probes of this cascade
	uint TileSize;       // directions per axis in a probe tile; directions = TileSize^2
	float IntervalStart; // ray interval of this cascade, in work pixels
	float IntervalLength;

	uint StepCount;      // samples per interval
	float Thickness;     // assumed depth of surfaces, game units
	float Strength;
	uint AOCascades;     // cascades whose occlusion counts toward AO

	uint2 ParentProbes;  // probe grid of cascade CascadeIndex + 1
	uint FrameIndex;
	float HistoryWeight;  // share of last frame kept in the resolve, 0 = none

	float2 ProbeJitter;  // this frame's offset of every probe grid, in cascade-0 probe spacings
	float DirectionOffset;  // this frame's rotation of every direction set, in cascade-0 sectors (0..1)
	float _pad1;

	float2 RcpTextureSize;  // 1 / allocated size of the work-grid textures; WorkSize may cover only part of them
	float2 _pad2;

	uint3 FarDims;       // far layer cells per axis; the texture stacks six faces along z
	uint FarEnabled;     // 1 when the far layer was built this frame (exteriors with Skylighting)
	float FarBounce;     // albedo of surfaces the far layer assumes around each cell
	float FarSky;        // weight of sky light in the far layer; 0 while the game's ambient is kept
	uint FarZenithEnabled;
	uint FarCoverageEnabled;  // fine Skylighting coverage available for coarse probe generation

	int3 InteriorBase;       // world index of the clipmap's lowest probe this frame
	uint InteriorEnabled;    // 1 when the interior layer ran this frame
	float InteriorStrength;  // multiplier on interior-layer light
	float InteriorBlend;     // share of a probe replaced by each of its updates
	uint InteriorReset;      // 1 on the frame the interior caches start over (new cell, first use)
	float _pad4;
	uint2 FullSize;
	uint2 _pad5;
};

static const uint kProbeSpacing0 = 2;
static const float kMinViewDepth = 18.0;  // Match SSGI’s first-person geometry cutoff.
uint ProbeSpacing0() { return kProbeSpacing0; }

SamplerState samplerPointClamp : register(s0);
SamplerState samplerLinearClamp : register(s1);

// Centre of probe p of a cascade with the given spacing, in work pixels, including this frame's jitter.
float2 ProbeCentre(uint2 p, uint spacing)
{
	return (p + 0.5) * spacing + (ProbeJitter - 0.5) * ProbeSpacing0();
}

float3 WorkToViewPosition(float2 workPos, float viewZ)
{
	float2 uv = workPos * RcpWorkSize;
	float3 p;
	p.xy = (NDCToViewMul * uv + NDCToViewAdd) * viewZ;
	p.z = viewZ;
	return p;
}

// Direction j of a probe with TileSize^2 directions, as an angle around the screen.
// The rotation is shared by every cascade and stays inside one cascade-0 sector, so each parent
// direction's sector still contains exactly its four children.
float2 DirectionFromIndex(uint j, uint directionCount)
{
	float a = ((j + 0.5) / directionCount + DirectionOffset / 4.0) * Math::TAU;
	return float2(cos(a), sin(a));
}

uint2 ProbeTexel(uint2 probe, uint j, uint tile)
{
	return probe * tile + uint2(j % tile, j / tile);
}

#endif
