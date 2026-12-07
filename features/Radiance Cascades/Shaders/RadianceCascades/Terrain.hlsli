// Off-screen light from the terrain: rays that leave the screen continue over Terrain Shadows'
// heightmap, and the ground they reach is lit by the sun (terrain shadow, Skylighting's sun probes,
// the slope's own angle) and the game's ambient, with an albedo measured from the screen.
// Include after Common.hlsli with TerrainHeight and AlbedoMap declared and
// TERRAIN_SHADOW_REGISTER defined.

#ifndef RC_TERRAIN_HLSLI
#define RC_TERRAIN_HLSLI

#include "Common/ColorManagement.hlsli"
#include "Common/FrameBuffer.hlsli"
#include "TerrainShadows/TerrainShadows.hlsli"

#if defined(IBL)
#	include "IBL/IBL.hlsli"
#endif
#if defined(PHYSICAL_SKY)
#	include "PhysicalSky/Common.hlsli"
#endif

static const uint kTerrainSteps = 12;
static const float kTerrainFirstStep = 64.0;
static const float kTerrainStepGrowth = 1.5;    // 12 steps reach about 8000 game units
static const float kTerrainHitDepth = 24.0;     // how far below the heightfield a sample must be to count as a hit
static const float kTerrainStartDepth = 128.0;  // origins further below it are under a bridge or in a cave: no trace

// Linear albedo of the surfaces off-screen light bounces from around camera-relative world position
// positionMS: the albedo map's top-down average of what the screen has shown there (AlbedoMapCS),
// filled in by the smoothed screen-wide average where it has seen too little, or the Bounce Albedo
// setting when nothing is measured.
float3 BounceAlbedoAt(float3 positionMS)
{
	float3 albedo = ColorManagement::SceneToLinear(FarBounce.xxx);
	[branch] if (GroundAlbedoMip != 0)
	{
		const float4 screen = AlbedoMap.Load(int3(0, kAlbedoCells, 0));
		if (screen.a > 1e-4)
			albedo = screen.rgb;
		const float2 grid = (positionMS.xy + FrameBuffer::CameraPosAdjust[0].xy) / kAlbedoCellSize - 0.5;
		const int2 base = (int2)floor(grid);
		const float2 f = grid - base;
		float4 sum = 0;
		[unroll] for (uint k = 0; k < 4; ++k)
		{
			const int2 cell = base + int2(k & 1, k >> 1);
			const float w = ((k & 1) ? f.x : 1 - f.x) * ((k >> 1) ? f.y : 1 - f.y);
			if (AlbedoCellInMap(cell)) {
				const float4 stored = AlbedoMap.Load(int3(AlbedoTexel(cell), 0));
				const float confidence = saturate(stored.a / kAlbedoConfident);
				sum += w * float4(stored.rgb * confidence, confidence);
			}
		}
		albedo = sum.rgb + saturate(1.0 - sum.a) * albedo;
	}
	return albedo;
}

// Terrain height at absolute world xy; far below everything outside the heightmap.
float TerrainHeightAt(float2 xyWS)
{
	const float2 uv = TerrainShadows::GetTerrainShadowUV(xyWS);
	if (any(uv <= 0) || any(uv >= 1))
		return -1e9;
	return lerp(TerrainHeightRange.x, TerrainHeightRange.y, TerrainHeight.SampleLevel(samplerLinearClamp, uv, 0));
}

float3 TerrainNormalAt(float2 xyWS, float spacing)
{
	float2 dims;
	TerrainHeight.GetDimensions(dims.x, dims.y);
	const float2 texel = max(abs(1.0 / (SharedData::terraOccSettings.Scale.xy * dims)), spacing);
	const float4 h = float4(
		TerrainHeightAt(xyWS + float2(texel.x, 0)), TerrainHeightAt(xyWS - float2(texel.x, 0)),
		TerrainHeightAt(xyWS + float2(0, texel.y)), TerrainHeightAt(xyWS - float2(0, texel.y)));
	if (any(h < -1e8))
		return float3(0, 0, 1);
	return normalize(float3((h.y - h.x) / (2.0 * texel.x), (h.w - h.z) / (2.0 * texel.y), 1.0));
}

// Marches from originWS along directionWS with growing steps; on a hit, hitWS is the surface point
// between the last sample above the heightfield and the first one below it.
bool TraceTerrain(float3 originWS, float3 directionWS, out float3 hitWS)
{
	hitWS = 0;
	float previousGap = originWS.z - TerrainHeightAt(originWS.xy);
	if (previousGap < -kTerrainStartDepth)
		return false;
	previousGap = max(previousGap, 0.0);
	float previousT = 0;
	float t = kTerrainFirstStep;
	[loop] for (uint i = 0; i < kTerrainSteps; ++i)
	{
		const float3 p = originWS + directionWS * t;
		const float gap = p.z - TerrainHeightAt(p.xy);
		if (gap < -kTerrainHitDepth) {
			hitWS = originWS + directionWS * lerp(previousT, t, saturate(previousGap / (previousGap - gap)));
			hitWS.z = TerrainHeightAt(hitWS.xy);
			return true;
		}
		previousGap = max(gap, 0.0);
		previousT = t;
		t *= kTerrainStepGrowth;
	}
	return false;
}

float TerrainShadowSafe(float3 p, SamplerState samp)
{
	return (FarTerrain & 4u) != 0 ? TerrainShadows::GetTerrainShadow(p, samp) : 1.0;
}

float3 SunLight()
{
	float3 sun = Color::DirectionalLight(SharedData::DirLightColor.rgb, SharedData::linearLightingSettings.isDirLightLinear);
#if defined(PHYSICAL_SKY)
	[branch] if ((EnvFlags & 4u) != 0 && SharedData::physSkyData.enabled)
		sun *= PhysSky::SampleDirLightTr(samplerLinearClamp);
#endif
	return sun;
}

float3 SceneAmbient(float3 n, float3 positionMS)
{
	float3 ambient = Color::Ambient(max(0, SharedData::GetAmbient(n)));
#if defined(IBL)
	[branch] if ((EnvFlags & kEnvIBL) != 0 && SharedData::iblSettings.EnableIBL)
		ambient = ImageBasedLighting::GetDiffuseIBL(ambient, -n, positionMS);
#endif
	return ambient;
}

// Linear radiance leaving terrain with normal n, on the same scale as the lit scene the cascades
// sample: albedo times the sun on the slope and the game's ambient (the share of it that bounces).
// sunVisibility is the terrain shadow times Skylighting's sun probes over the hit's footprint.
float3 TerrainRadiance(float3 n, float3 positionMS, float sunVisibility, float3 albedo)
{
	const float sun = saturate(dot(n, SharedData::DirLightDirection.xyz)) * sunVisibility;
	const float3 light = SunLight() * sun + SceneAmbient(n, positionMS) * AmbientBounce;
	return ColorManagement::SceneToLinear(light) * albedo;
}

#endif
