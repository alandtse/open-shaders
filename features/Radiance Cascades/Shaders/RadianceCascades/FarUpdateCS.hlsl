// Exterior far layer: one ambient cube of incoming radiance per cell of a coarse grid laid over
// Skylighting's probe volume (half or quarter of its resolution per axis).
//
// Each face d holds the radiance arriving from around d:
//   sky    = sky visibility toward d (Skylighting's probe) * the game's directional ambient toward d
//   bounce = the part of d hidden from the sky * sunlit surface radiance seen around d
// The surfaces seen around d are found with short rays through Skylighting's sun visibility: a ray
// that crosses sunlit air before running out ends on a surface the sun reaches (downward rays only). A cell in shade
// (under an overhang, beside a cliff) so still gathers the sunlit ground beyond its own shadow.
// Each surface faces back along the ray, tilted toward the sky, with the measured screen-average albedo.
// Cells more than a cell below the terrain heightmap are never read and skip their rays.
//
// The grid is rebuilt every frame from the current Skylighting state, so it needs no history and
// follows the volume as it scrolls. Faces are stacked along z: face f of cell (x, y, z) lives at
// texel (x, y, z + f * FarDims.z), in the order +X -X +Y -Y +Z -Z.

#include "Common/ColorManagement.hlsli"
#include "Common/Spherical Harmonics/SphericalHarmonics.hlsli"
#include "RadianceCascades/Common.hlsli"

Texture3D<float4> SkyProbes : register(t0);           // Skylighting probe array (sky visibility, sh2)
Texture3D<float> SunVisibilityProbes : register(t1);  // Skylighting shadow visibility, 1 = sunlit

Texture2D<float4> AlbedoMap : register(t2);  // AlbedoMapCS
Texture2D<float> TerrainHeight : register(t3);
#define TERRAIN_SHADOW_REGISTER t4
#include "RadianceCascades/Terrain.hlsli"

Texture2D<float> FarZenithDepth : register(t5);
Texture3D<uint> FineProbeCoverage : register(t6);
#include "Common/SkylightingZenith.hlsli"

RWTexture3D<float3> OutFar : register(u0);

static const uint kRayCount = 14;
static const float3 kRays[kRayCount] = {
	float3(1, 0, 0), float3(-1, 0, 0), float3(0, 1, 0), float3(0, -1, 0), float3(0, 0, 1), float3(0, 0, -1),
	float3(0.57735, 0.57735, 0.57735), float3(-0.57735, 0.57735, 0.57735), float3(0.57735, -0.57735, 0.57735), float3(-0.57735, -0.57735, 0.57735),
	float3(0.57735, 0.57735, -0.57735), float3(-0.57735, 0.57735, -0.57735), float3(0.57735, -0.57735, -0.57735), float3(-0.57735, -0.57735, -0.57735)
};
static const uint kRaySteps = 5;
static const float kRayDistances[kRaySteps] = { 2, 4, 7, 11, 16 };  // Skylighting cells, about 40 game units each

static const float kReachBand = 3.0;

float SunVisibility(int3 cellID, uint coarseCoverage)
{
	cellID = clamp(cellID, 0, (int3)SkyDims() - 1);
	if (!SharedData::skylightingSettings.ShadowDataAvailable)
		return 0;
	const uint3 texID = (uint3(cellID) + SharedData::skylightingSettings.ArrayOrigin.xyz) % SkyDims();
	if (FarCoverageEnabled && coarseCoverage != Skylighting::COVERAGE_UNKNOWN) {
		const uint coverage = FineProbeCoverage[texID];
		if (coverage != Skylighting::COVERAGE_UNKNOWN && coverage != coarseCoverage)
			return 0;
	}
	return SunVisibilityProbes[texID];
}

[numthreads(4, 4, 4)] void main(uint3 dtid : SV_DispatchThreadID) {
	if (any(dtid >= FarDims))
		return;

	// The 2x2x2 Skylighting cells at the centre of this far cell's footprint.
	const float3 div = (float3)SkyDims() / FarDims;
	const float3 phase = (float3)Skylighting::FarPhase(FarDims);
	const int3 base = (int3)floor((dtid + 0.5) * div - phase) - 1;

	[branch] if (TerrainBound != 0)
	{
		const float3 topMS = (float3((dtid.xy + 0.5) / FarDims.xy, (dtid.z + 1.0) / FarDims.z) - phase / SkyDims() - 0.5) * SkyVolumeSize() + SharedData::skylightingSettings.PosOffset.xyz;
		const float3 topWS = topMS + FrameBuffer::CameraPosAdjust[0].xyz;
		if (topWS.z < TerrainHeightAt(topWS.xy) - SkyVolumeSize().z / FarDims.z) {
			[unroll] for (uint f = 0; f < 6; ++f)
				OutFar[uint3(dtid.xy, dtid.z + f * FarDims.z)] = 0;
			return;
		}
	}

	const float3 volumeSize = SkyVolumeSize();
	const float3 coarseCentreMS = ((dtid + 0.5) / FarDims - phase / SkyDims() - 0.5) * volumeSize + SharedData::skylightingSettings.PosOffset.xyz;
	uint coarseCoverage = Skylighting::COVERAGE_UNKNOWN;
	if (FarCoverageEnabled && SharedData::skylightingSettings.ZenithValid)
		coarseCoverage = Skylighting::GetZenithCoverage(FarZenithDepth, coarseCentreMS);
	sh2 sky = 0, unknownSky = 0;
	float sun = 0, unknownSun = 0, sampleCount = 0, unknownCount = 0;
	[unroll] for (uint k = 0; k < 8; ++k)
	{
		const int3 cellID = clamp(base + int3(k & 1, (k >> 1) & 1, k >> 2), 0, (int3)SkyDims() - 1);
		const uint3 texID = (cellID + SharedData::skylightingSettings.ArrayOrigin.xyz) % SkyDims();
		const uint coverage = FarCoverageEnabled ? FineProbeCoverage[texID] : Skylighting::COVERAGE_UNKNOWN;
		if (coarseCoverage != Skylighting::COVERAGE_UNKNOWN && coverage != Skylighting::COVERAGE_UNKNOWN && coverage != coarseCoverage)
			continue;
		const sh2 sampleSky = SkyProbes[texID];
		const float sampleSun = SharedData::skylightingSettings.ShadowDataAvailable ? SunVisibilityProbes[texID] : 0;
		if (coarseCoverage != Skylighting::COVERAGE_UNKNOWN && coverage == Skylighting::COVERAGE_UNKNOWN) {
			unknownSky += sampleSky;
			unknownSun += sampleSun;
			unknownCount += 1;
		} else {
			sky += sampleSky;
			sun += sampleSun;
			sampleCount += 1;
		}
	}
	if (sampleCount == 0) {
		sky = unknownSky;
		sun = unknownSun;
		sampleCount = unknownCount;
	}
	if (sampleCount == 0) {
		[unroll] for (uint f = 0; f < 6; ++f)
			OutFar[uint3(dtid.xy, dtid.z + f * FarDims.z)] = 0;
		return;
	}
	sky /= sampleCount;
	sun /= sampleCount;

	// Sunlit surface seen along each ray: the brightest sun visibility the ray crosses, times the
	// sun's cosine on a surface facing back along the ray and tilted up toward the sky.
	const float3 L = SharedData::DirLightDirection.xyz;
	const float3 centre = (dtid + 0.5) * div - phase;
	float rayLight[kRayCount];
	[unroll] for (uint r = 0; r < kRayCount; ++r)
	{
		const float3 ray = kRays[r];
		// Do not interpret sunlit air in horizontal or upward rays as lit terrain.
		rayLight[r] = 0;
		if (ray.z >= 0)
			continue;
		const float3 tilt = normalize(ray + float3(0, 0, 1.001));
		const float open = saturate(SphericalHarmonics::FuncProductIntegral(sky, SphericalHarmonics::EvaluateCosineLobe(tilt)) * Math::INV_PI);
		const float reach = lerp(kRayDistances[0], kRayDistances[kRaySteps - 1], open);
		float lit = sun;
		[loop] for (uint s = 0; s < kRaySteps && lit < 0.99 && kRayDistances[s] < reach + kReachBand; ++s)
			lit = max(lit, SunVisibility((int3)floor(centre + ray * kRayDistances[s]), coarseCoverage) * saturate(1.0 + (reach - kRayDistances[s]) / kReachBand));
		const float3 facing = float3(-ray.xy, 1.0 - ray.z);
		const float facingLength = length(facing);
		const float3 surfaceNormal = facingLength > 1e-3 ? facing / max(facingLength, 1e-3) : -ray;
		rayLight[r] = lit * saturate(dot(surfaceNormal, L));
	}

	// Sunlight worked out in the game's own lighting space (no 1/pi: the game's diffuse is
	// albedo * light * cos) and then converted, so the bounce lands on the same scale as the lit
	// scene the near layer samples.
	const float3 sunLight = SunLight();
	const float3 cellMS = coarseCentreMS;
	const float3 albedo = BounceAlbedo();

	static const float3 kFaces[6] = { float3(1, 0, 0), float3(-1, 0, 0), float3(0, 1, 0), float3(0, -1, 0), float3(0, 0, 1), float3(0, 0, -1) };
	[unroll] for (uint f = 0; f < 6; ++f)
	{
		const float3 d = kFaces[f];
		float lit = 0;
		float weight = 0;
		[unroll] for (uint r = 0; r < kRayCount; ++r)
		{
			const float w = saturate(dot(kRays[r], d));
			lit += w * rayLight[r];
			weight += w;
		}
		const float3 surfaceNormal = normalize(float3(-d.xy, 1.0 - d.z) + (d.z > 0.5 ? -d : 0.0));
		const float3 bounce = ColorManagement::SceneToLinear(sunLight * (lit / weight) + SceneAmbient(surfaceNormal, cellMS) * AmbientBounce) * albedo;
		float vis = saturate(SphericalHarmonics::FuncProductIntegral(sky, SphericalHarmonics::EvaluateCosineLobe(d)) * Math::INV_PI);
		float3 skyRadiance = ColorManagement::SceneToLinear(SceneAmbient(d, cellMS));
		OutFar[uint3(dtid.xy, dtid.z + f * FarDims.z)] = vis * skyRadiance * FarSky + (1.0 - vis) * bounce;
	}
}
