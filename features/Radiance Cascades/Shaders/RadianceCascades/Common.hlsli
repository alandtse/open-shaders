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

	uint2 WorkSize;  // half-resolution grid in use this frame (dynamic resolution applied)
	float2 RcpWorkSize;

	float2 FullUVScale;  // work uv -> uv in the full-resolution engine targets
	uint CascadeIndex;
	uint CascadeCount;

	uint ProbeSpacing;    // work pixels between probes of this cascade
	uint TileSize;        // directions per axis in a probe tile; directions = TileSize^2
	float IntervalStart;  // ray interval of this cascade, in work pixels
	float IntervalLength;

	uint StepCount;   // samples per interval
	float Thickness;  // assumed depth of surfaces, game units
	float Strength;
	uint AOCascades;  // cascades whose occlusion counts toward AO

	uint2 ParentProbes;  // probe grid of cascade CascadeIndex + 1
	uint FrameIndex;
	float HistoryWeight;  // share of last frame kept in the resolve, 0 = none

	float2 ProbeJitter;     // this frame's offset of the cascade-0 probe grid, in cascade-0 probe spacings
	float DirectionOffset;  // this frame's rotation of every direction set, in cascade-0 sectors (0..1)
	float AOPower;

	float2 RcpTextureSize;  // 1 / allocated size of the work-grid textures; WorkSize may cover only part of them
	uint2 FullSize;         // full-resolution pixels in use this frame

	uint3 FarDims;        // far layer cells per axis; the texture stacks six faces along z
	uint FarEnabled;      // 1 when the far layer was built this frame (exteriors with Skylighting)
	float FarBounce;      // albedo of surfaces the far layer assumes around each cell
	float FarSky;         // weight of sky light in the far layer; 0 while the game's ambient is kept whole
	float AORadius;       // distance past which a surface no longer darkens the AO, game units
	float AmbientAmount;  // share of the ambient's occlusion taken from the traced environment

	int3 InteriorBase;       // world index of the clipmap's lowest probe this frame
	uint InteriorEnabled;    // 1 when the interior layer ran this frame
	float InteriorStrength;  // multiplier on interior-layer light
	float InteriorBlend;     // share of a probe replaced by each of its updates
	uint InteriorReset;      // 1 on the frame the interior caches start over (new cell, first use)
	float AmbientBounce;     // share of the game's ambient term kept in the radiance; 1 leaves the lit scene as it is

	uint EnvFlags;          // kEnvSkylighting, kEnvIBL: which environment inputs are bound
	float MultiBounce;      // share of last frame's indirect light that bounces again; 0 without history
	uint DetailAO;          // 1 when the full-resolution traced AO (CORTAO) is bound for the upsample
	float DetailAOHistory;  // share of last frame's traced AO kept; 0 without usable history

	uint TerrainBound;          // terrain heightmap is bound for far-layer underground rejection
	uint MeasureAlbedo;         // measured screen average for GI; spatial cells remain available to RR/water
	float2 TerrainHeightRange;  // world z of heightmap values 0 and 1

	float InteriorReach;  // indoors, distance past which the screen trace leaves light to the interior probes; 0 = no limit
	uint FarZenithEnabled;
	uint FarCoverageEnabled;
	uint _padInterior;

	int2 AlbedoOrigin;      // world cell of the albedo map's lowest corner this frame
	int2 AlbedoPrevOrigin;  // the same last frame; texels now holding another cell start over
};

static const float kSkyViewZ = 1e7;
static const float kFirstPersonDepth = 16.5;  // view depth below which a pixel is the first-person body or weapon; mirrors LightLimitFix::CONTACT_SHADOW_FIRST_PERSON_MAX_DEPTH
static const uint kEnvSkylighting = 1;
static const uint kEnvIBL = 2;
uint3 SkyDims() { return max(SharedData::skylightingSettings.ArrayDims, uint3(1, 1, 1)); }
float3 SkyVolumeSize() { return max(SharedData::skylightingSettings.ProbeArrayWorldSize, 10000.0) * float3(1, 1, 0.5); }
static const uint kProbeSpacing0 = 2;
static const uint kTile0 = 2;
uint ProbeSpacing0() { return kProbeSpacing0; }

// Albedo map: top-down world cells around the camera, stored toroidally; row kAlbedoCells holds the
// smoothed screen-wide average in texel 0. Mirrors RadianceCascades::kAlbedoCells.
static const int kAlbedoCells = 256;
static const float kAlbedoCellSize = 64.0;  // game units; shared with terrain reflections
static const float kAlbedoSplatScale = 1024.0;

// Bound the worst-case sum even when every work pixel lands in one cell.
float AlbedoCellSplatScale()
{
	return min(kAlbedoSplatScale, 2.0e9 / max((float)WorkSize.x * WorkSize.y, 1.0) / 1.1);
}

static const float kAlbedoHistory = 20.0;   // frames of weight an albedo map cell averages over
static const float kAlbedoConfident = 8.0;  // accumulated weight at which a cell no longer leans on the screen-wide average

// Texel of the albedo map that holds world cell `cell`; kAlbedoCells is a power of two, so the mask
// is a modulo that stays positive for negative cells.
int2 AlbedoTexel(int2 cell)
{
	return cell & (kAlbedoCells - 1);
}

bool AlbedoCellInMap(int2 cell)
{
	return all(cell >= AlbedoOrigin) && all(cell < AlbedoOrigin + kAlbedoCells);
}

SamplerState samplerPointClamp : register(s0);
SamplerState samplerLinearClamp : register(s1);

// Centre of probe p of a cascade with the given spacing, in work pixels, including this frame's jitter on cascade 0.
float2 ProbeCentre(uint2 p, uint spacing)
{
	return (p + 0.5) * spacing + (spacing == kProbeSpacing0 ? (ProbeJitter - 0.5) * ProbeSpacing0() : 0.0);
}

float3 WorkToViewPosition(float2 workPos, float viewZ)
{
	float2 uv = workPos * RcpWorkSize;
	float3 p;
	p.xy = (NDCToViewMul * uv + NDCToViewAdd) * viewZ;
	p.z = viewZ;
	return p;
}

// Full-resolution pixel under the centre of work pixel p. Integer maths: the centre sits on a
// full-resolution texel corner, where a point sampler's choice of texel is not defined.
uint2 WorkToFullPixel(uint2 p)
{
	return min(((p * 2 + 1) * FullSize) / (WorkSize * 2), FullSize - 1);
}

// Direction j of a probe with TileSize^2 directions, as an angle around the screen.
// The rotation is shared by every cascade and stays inside one cascade-0 sector, so each parent
// direction's sector still contains exactly its four children.
float2 DirectionFromIndex(uint j, uint directionCount)
{
	float a = ((j + 0.5) / directionCount + DirectionOffset / 4.0) * Math::TAU;
	return float2(cos(a), sin(a));
}

uint SpreadBits(uint v)
{
	v = (v | (v << 8)) & 0x00FF00FFu;
	v = (v | (v << 4)) & 0x0F0F0F0Fu;
	v = (v | (v << 2)) & 0x33333333u;
	return (v | (v << 1)) & 0x55555555u;
}

// Morton order: the four directions of the cascade above that subdivide this one fill the 2x2 block at 2 * local.
uint DirectionIndex(uint2 local)
{
	return SpreadBits(local.x) | (SpreadBits(local.y) << 1);
}

#endif
