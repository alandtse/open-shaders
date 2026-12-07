// One cascade of screen-space radiance cascades. Run from the top cascade down to 0.
// Each thread is one direction of one probe: it marches its screen interval in equal strata, takes
// each sample as a flat patch of surface spanning its stratum, gathers the light the patches show
// with a visibility bitmask, then merges the remaining transmittance with the four child
// directions of the cascade above (its four nearest probes, weighted toward those on the same surface;
// the next ring out when none of the four is).
// A probe's directions are stored in Morton order, so those four are one filtered read.
// The top cascade has no parent: the share its rays leave open is merged down, and cascade 0 fills it
// indoors from the interior layer's probes (surfaces the camera has seen), outdoors from off-screen
// light the top probes store per world direction.
// Outdoors the top probes store only the terrain they reach; directions that reach none take the far
// layer at cascade 0's own probe, so the far layer is read at every pixel rather than at the sparse,
// screen-anchored top probes.
// Indoors the screen trace only counts surfaces within InteriorReach of the probe; past it every
// direction stays open for the probes, so distant light does not change with what is on screen.
// Outdoors each stored direction is a world-space ray over the terrain heightmap that falls back to
// the far layer when it reaches no terrain.
// Output: rgb merged radiance (cosine-weighted at the probe), a merged near-field visibility for AO.

#include "RadianceCascades/Common.hlsli"
#include "RadianceCascades/Environment.hlsli"
#include "RadianceCascades/Interior.hlsli"

Texture2D<float4> DepthNormal : register(t0);
Texture2D<float4> Radiance : register(t1);
Texture2D<float4> Parent : register(t2);  // merged output of cascade CascadeIndex + 1
Texture2D<float2> DepthSlope : register(t3);
Texture2D<float4> ParentMoment : register(t4);

// Interior probe clipmap, one texture per ambient-cube face times validity (InteriorPublishCS), toroidal.
Texture3D<float3> InteriorPX : register(t5);
Texture3D<float3> InteriorNX : register(t6);
Texture3D<float3> InteriorPY : register(t7);
Texture3D<float3> InteriorNY : register(t8);
Texture3D<float3> InteriorPZ : register(t9);
Texture3D<float3> InteriorNZ : register(t10);
Texture3D<uint4> InteriorInfo : register(t11);  // per probe: six face reaches as halves (xyz), validity and relocation (w, PackProbeState)
SamplerState samplerLinearWrap : register(s2);
Texture2D<float4> ParentEnv : register(t12);
Texture3D<float3> FarRadiance : register(t14);  // exterior far layer, six ambient-cube faces stacked along z (FarUpdateCS)

Texture2D<float> FarZenithDepth : register(t21);
#include "RadianceCascades/FarLayer.hlsli"

Texture2D<float> TerrainHeight : register(t15);
#define TERRAIN_SHADOW_REGISTER t16
Texture2D<float4> AlbedoMap : register(t24);           // AlbedoMapCS
Texture3D<float> SunVisibilityProbes : register(t18);  // Skylighting's sun visibility, 1 = sunlit
#include "RadianceCascades/Terrain.hlsli"

Texture2D<float4> OffscreenField : register(t19);
Texture2D<float> ParentShare : register(t20);

RWTexture2D<float4> OutCascade : register(u0);
RWTexture2D<float4> OutMoment : register(u1);  // luminance arriving: xyz summed by view direction, w total, not cosine-weighted
RWTexture2D<float4> OutEnv : register(u2);     // a: this direction's share of the probe's unoccluded environment light, rgb: a times the part of it left unblocked
RWTexture2D<float4> OutOffscreen : register(u3);
RWTexture2D<float> OutShare : register(u4);

// Linear luminance above which a single sample is compressed (lit diffuse surfaces sit well below).
static const float kMaxSampleLuminance = 8.0;

static const float kPatchDepthRatio = 2.0;

// Marks the elevation range [lo, hi] (0 = along the normal, 1 = along the tangent plane) in a 32-bit mask.
uint ElevationBits(float lo, float hi)
{
	uint a = (uint)round(saturate(lo) * 32.0);
	uint b = (uint)round(saturate(hi) * 32.0);
	uint width = b > a ? b - a : 0;
	return width >= 32 ? 0xFFFFFFFFu : (((1u << width) - 1u) << a);
}

float CosineWeight(uint bits)
{
	const float count = countbits(bits);
	const float indexSum = countbits(bits & 0xAAAAAAAAu) + 2.0 * countbits(bits & 0xCCCCCCCCu) + 4.0 * countbits(bits & 0xF0F0F0F0u) +
	                       8.0 * countbits(bits & 0xFF00FF00u) + 16.0 * countbits(bits & 0xFFFF0000u);
	return (count - (indexSum + 0.5 * count) / 32.0) / 32.0;
}

float Elevation(float3 offset, float3 N, float minLength2)
{
	const float length2 = dot(offset, offset);
	return length2 > minLength2 ? 1.0 - dot(offset * rsqrt(length2), N) : 1.0;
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

static const float kHiddenProbeWeight = 0.05;  // floor on a hidden probe's share, so a point no probe sees still gets light

// Interior probe radiance arriving along direction at view-space position P.
// Trilinear over the eight probes round a point half a probe spacing in front of the surface, less each
// probe the further it sits behind the surface's plane: those see the surface, or what lies past it,
// from behind. Faded out near the clipmap's edge.
// Probes are tested at their relocated positions and mostly dropped when the point lies outside their reach box.
float3 InteriorRadiance(float3 P, float3 N, float3 direction)
{
	const float3 nWS = normalize(FrameBuffer::ViewToWorld(N, false));
	const float3 dWS = normalize(FrameBuffer::ViewToWorld(direction, false));
	const float3 surfaceWS = FrameBuffer::ViewToWorld(P);
	const float3 offsetWS = surfaceWS + nWS * kProbeSpacing * 0.5;
	const float fade = InteriorClipmapFade(offsetWS);

	const float3 surfaceAbs = surfaceWS + FrameBuffer::CameraPosAdjust[0].xyz;
	const float3 offsetAbs = offsetWS + FrameBuffer::CameraPosAdjust[0].xyz;
	const float3 grid = offsetAbs / kProbeSpacing - 0.5;
	const int3 base = (int3)floor(grid);
	const float3 f = grid - base;
	float3 sum = 0;
	float validSum = 0;
	float weightSum = 0;
	[branch] if (fade > 0)
	{
		[unroll] for (uint corner = 0; corner < 8; ++corner)
		{
			const int3 o = int3(corner & 1, (corner >> 1) & 1, corner >> 2);
			const int3 wi = base + o;
			const int3 t = wi & (int)(kProbeDim - 1);
			const uint4 info = InteriorInfo.Load(int4(t, 0));
			float valid;
			float3 relocation;
			UnpackProbeState(info.w, valid, relocation);
			const float3 probeAbs = (wi + 0.5) * kProbeSpacing + relocation;
			const float3 tri = lerp(1.0 - f, f, (float3)o);
			const float side = saturate(dot(probeAbs - surfaceAbs, nWS) / (0.5 * kProbeSpacing) + 0.5);
			const float w = tri.x * tri.y * tri.z * side * side;
			const float3 v = offsetAbs - probeAbs;
			const float3 reach = f16tof32(v >= 0 ? info.xyz & 0xFFFF : info.xyz >> 16);
			const float3 inside = saturate(1.0 - (abs(v) - reach) / (0.5 * kProbeSpacing));
			const float visible = max(inside.x * inside.y * inside.z, kHiddenProbeWeight);
			const float wv = w * visible * visible;
			sum += wv * InteriorFace(t, dWS);
			validSum += wv * valid;
			weightSum += wv;
		}
	}
	const float norm = weightSum > 1e-6 ? fade / max(validSum, 0.125 * weightSum) : 0.0;
	return sum * norm * InteriorStrength;
}

// Skylighting's sun visibility at a camera-relative world position; 1 outside its volume or unbound.
float SunVisibilityAt(float3 positionMS)
{
	const float3 cell = (positionMS - SharedData::skylightingSettings.PosOffset.xyz) / SkyVolumeSize() * SkyDims() + SkyDims() * 0.5;
	if ((FarTerrain & kTerrainSunProbes) == 0 || any(cell < 0) || any(cell >= (float3)SkyDims()))
		return 1.0;
	if (!SharedData::skylightingSettings.ShadowDataAvailable)
		return 1.0;
	return SunVisibilityProbes[((uint3)cell + SharedData::skylightingSettings.ArrayOrigin.xyz) % SkyDims()];
}

static const float kTerrainMaxFootprint = 2048.0;
static const float2 kFootprintTaps[5] = { float2(0, 0), float2(0.5, 0.5), float2(-0.5, 0.5), float2(0.5, -0.5), float2(-0.5, -0.5) };

// Light arriving from off screen outdoors along direction at view-space position P on a surface
// with normal N from the terrain the ray reaches. coneAngle is the width the ray stands for; the hit
// is lit as the average over the patch of terrain that cone covers. a is 1 when the ray reaches no
// terrain and the far layer has to supply the light instead.
float4 TerrainLight(float3 P, float3 N, float3 direction, float coneAngle)
{
	bool terrainHit = false;
	float3 originWS = 0;
	float3 hitWS = 0;
	[branch] if ((FarTerrain & kTerrainHeight) != 0)
	{
		const float3 nWS = normalize(FrameBuffer::ViewToWorld(N, false));
		const float3 dWS = normalize(FrameBuffer::ViewToWorld(direction, false));
		originWS = FrameBuffer::ViewToWorld(P) + nWS * 16.0 + FrameBuffer::CameraPosAdjust[0].xyz;
		terrainHit = TraceTerrain(originWS, dWS, hitWS);
	}
	float4 result = float4(0, 0, 0, 1);
	[branch] if (terrainHit)
	{
		const float footprint = min(distance(hitWS, originWS) * coneAngle, kTerrainMaxFootprint);
		const float3 n = TerrainNormalAt(hitWS.xy, footprint * 0.5);
		const float3 above = float3(0, 0, SkyVolumeSize().z / SkyDims().z) - FrameBuffer::CameraPosAdjust[0].xyz;
		float sun = 0;
		[unroll] for (uint k = 0; k < 5; ++k)
		{
			const float2 xy = hitWS.xy + kFootprintTaps[k] * footprint;
			const float height = TerrainHeightAt(xy);
			const float3 tapWS = float3(xy, height < -1e8 ? hitWS.z : height);
			sun += TerrainShadowSafe(tapWS + n * 32.0, samplerLinearClamp) * SunVisibilityAt(tapWS + above);
		}
		const float3 hitMS = hitWS - FrameBuffer::CameraPosAdjust[0].xyz;
		const float3 albedo = BounceAlbedoAt(hitMS);
		float3 L = TerrainRadiance(n, hitMS, sun * 0.2, albedo);
		// The extra bounces on-screen ground gets from last frame's indirect light (PrepCS), with the
		// far layer along the slope's normal standing in for that light, so ground keeps its
		// brightness as it leaves the screen.
		[branch] if (FarEnabled && MultiBounce > 0)
			L += FarLightMS(hitMS, n, n) * (albedo * MultiBounce * min(Strength, 1.0));
		result = float4(L, 0.0);
	}
	return result;
}

// Off-screen light outdoors: the terrain the ray reaches, else the far layer at P.
float3 OffscreenRadiance(float3 P, float3 N, float3 direction, float coneAngle)
{
	const float4 terrain = TerrainLight(P, N, direction, coneAngle);
	float3 L = terrain.rgb;
	[branch] if (FarEnabled && terrain.a > 0)
		L += terrain.a * FarLight(P, N, direction);
	return L;
}

float3 SliceTangent(float3 P, float3 N, float3 rayStep)
{
	const float3 tangent = P * dot(N, rayStep) - rayStep * dot(N, P);
	return tangent * ((dot(tangent, rayStep) < 0 ? -1.0 : 1.0) * rsqrt(max(dot(tangent, tangent), 1e-20)));
}

static const float kMeanCosine = 0.65625;  // cosine-weighted mean of the four elevation bands below
static const float3 kLuminance = float3(0.2126, 0.7152, 0.0722);

float2 OctEncode(float3 n)
{
	n /= abs(n.x) + abs(n.y) + abs(n.z);
	const float2 o = n.z >= 0 ? n.xy : (1.0 - abs(n.yx)) * (n.xy >= 0 ? 1.0 : -1.0);
	return o * 0.5 + 0.5;
}

float3 OctDecode(float2 uv)
{
	const float2 f = uv * 2.0 - 1.0;
	float3 n = float3(f, 1.0 - abs(f.x) - abs(f.y));
	const float t = saturate(-n.z);
	n.xy += n.xy >= 0 ? -t : t;
	return normalize(n);
}

// The top probes' terrain light toward direction (rgb) and the share of it that reached no terrain (a),
// bilinear over the four nearest top probes, weighted toward those on the plane of the surface at P.
float4 OffscreenFieldAt(float2 probePos, float3 P, float3 N, float viewZ, float3 direction)
{
	const uint topSpacing = kProbeSpacing0 << (CascadeCount - 1);
	const float cells = min(kTile0 << (CascadeCount - 1), kFieldCells);
	const int2 topProbes = (int2)((WorkSize + topSpacing - 1) / topSpacing);
	float2 fieldSize;
	OffscreenField.GetDimensions(fieldSize.x, fieldSize.y);
	const float2 cell = clamp(OctEncode(normalize(FrameBuffer::ViewToWorld(direction, false))) * cells, 0.5, cells - 0.5);
	const float2 grid = probePos / topSpacing - 0.5;
	const int2 base = (int2)floor(grid);
	const float2 f = grid - base;
	const float tolerance = max(viewZ * 0.05, 1.0);
	float4 sum = 0;
	float wsum = 0;
	[unroll] for (uint k = 0; k < 4; ++k)
	{
		const int2 q = clamp(base + int2(k & 1, k >> 1), 0, topProbes - 1);
		const uint2 probePixel = (uint2)clamp(ProbeCentre((uint2)q, topSpacing), 0.5, (float2)WorkSize - 0.5);
		const float probeZ = DepthNormal[probePixel].x;
		const float valid = probeZ > SharedData::CameraData.y && probeZ <= 1e6;
		const float3 Q = WorkToViewPosition(probePixel + 0.5, probeZ);
		const float w = valid * ((k & 1) ? f.x : 1 - f.x) * ((k >> 1) ? f.y : 1 - f.y) * (exp(-abs(dot(Q - P, N)) / tolerance) + 1e-3);
		sum += w * OffscreenField.SampleLevel(samplerLinearClamp, (q * cells + cell) / fieldSize, 0);
		wsum += w;
	}
	return wsum > 1e-6 ? sum / wsum : float4(0, 0, 0, 1);
}

static const float kParentRingThreshold = 0.25;  // weight of same-surface parents below which the outer ring is read
static const float kParentRingWeight = 0.5;

// Parent probe pp's merged light toward this direction (the four child directions of `local`, one
// filtered read each), and its affinity: how much it lies on the plane of, and faces like, the
// surface at P with normal N.
void ReadParent(int2 pp, uint2 local, uint parentTile, float2 parentSize, bool traceAmbient, float3 P, float3 N, float viewZ,
	out float4 sum, out float4 sumMoment, out float4 sumEnv, out float sumShare, out float affinity)
{
	const float2 parentUV = ((uint2)pp * parentTile + 2 * local + 1) / parentSize;
	sum = Parent.SampleLevel(samplerLinearClamp, parentUV, 0);
	sumMoment = ParentMoment.SampleLevel(samplerLinearClamp, parentUV, 0);
	sumEnv = 0;
	[branch] if (traceAmbient)
		sumEnv = ParentEnv.SampleLevel(samplerLinearClamp, parentUV, 0);
	sumShare = ParentShare.SampleLevel(samplerLinearClamp, parentUV, 0);

	const uint2 parentPixel = (uint2)clamp(ProbeCentre((uint2)pp, ProbeSpacing * 2), 0.5, (float2)WorkSize - 0.5);
	const float4 parentDN = DepthNormal[parentPixel];
	const float3 parentP = WorkToViewPosition(parentPixel + 0.5, parentDN.x);
	const float facing = saturate(dot(parentDN.yzw, N));
	affinity = exp(-abs(dot(parentP - P, N)) / max(viewZ * 0.05, 1.0)) * (facing * facing + 0.02);
}

float4 TopEnvironment(float3 P, float3 N, float3 rayStep, uint mask)
{
	const float3 nWS = normalize(FrameBuffer::ViewToWorld(N, false));
	const float3 tWS = normalize(FrameBuffer::ViewToWorld(SliceTangent(P, N, rayStep), false));
	const Environment environment = LoadEnvironment(FrameBuffer::ViewToWorld(P), nWS);

	float3 open = 0;
	float3 full = 0;
	[unroll] for (uint k = 0; k < 4; ++k)
	{
		const uint band = 0xFFu << (8 * k);
		const float cosine = 0.875 - 0.25 * k;
		const float3 L = EnvironmentRadiance(environment, cosine * nWS + sqrt(1.0 - cosine * cosine) * tWS);
		open += CosineWeight(band & ~mask) * L;
		full += CosineWeight(band) * L;
	}
	const float fullLuminance = dot(full, kLuminance);
	const float3 share = (open + 0.02 * dot(open, kLuminance)) / max(full + 0.02 * fullLuminance, 1e-12);
	const float weight = fullLuminance / max(dot(EnvironmentRadiance(environment, kMeanCosine * nWS), kLuminance), 1e-6);
	return float4(share * weight, weight);
}

[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID) {
	const uint tile = TileSize;
	const uint dirCount = tile * tile;
	const uint2 probe = dtid.xy / tile;
	const uint2 local = dtid.xy % tile;
	const uint j = DirectionIndex(local);

	if (any(probe * ProbeSpacing >= WorkSize)) {
		OutCascade[dtid.xy] = float4(0, 0, 0, 1);
		OutMoment[dtid.xy] = 0;
		OutEnv[dtid.xy] = 0.5;
		OutOffscreen[dtid.xy] = 0;
		OutShare[dtid.xy] = 0;
		return;
	}

	const float2 probePos = clamp(ProbeCentre(probe, ProbeSpacing), 0.5, (float2)WorkSize - 0.5);
	const uint2 probePixel = (uint2)probePos;

	const float4 dn = DepthNormal[probePixel];
	const float viewZ = dn.x;
	const bool firstPerson = viewZ < kFirstPersonDepth;
	const bool outdoorOffscreen = FarEnabled || FarTerrain != 0;
	float3 N = dn.yzw;
	const float3 P = WorkToViewPosition(probePixel + 0.5, viewZ);
	[branch] if (ProbeSpacing > kProbeSpacing0 && viewZ > SharedData::CameraData.y && viewZ <= 1e6)
	{
		float3 normalSum = 0;
		[unroll] for (uint k = 0; k < 16; ++k)
		{
			const float2 offset = (float2(k & 3, k >> 2) - 1.5) * (ProbeSpacing * 0.25);
			const uint2 q = (uint2)clamp(probePos + offset, 0.5, (float2)WorkSize - 0.5);
			const float4 qdn = DepthNormal[q];
			const float3 Q = WorkToViewPosition(q + 0.5, qdn.x);
			const float w = (qdn.x <= 1e6) * exp(-abs(dot(Q - P, dn.yzw)) / max(viewZ * 0.05, 1.0)) * saturate(dot(qdn.yzw, dn.yzw) + 0.5);
			normalSum += w * qdn.yzw;
		}
		N = dot(normalSum, normalSum) > 1e-8 ? normalize(normalSum) : N;
	}

	const float2 dir = DirectionFromIndex(j, dirCount);

	// Sky / first-person / invalid: nothing to gather.
	if (viewZ <= SharedData::CameraData.y || viewZ > 1e6) {
		OutCascade[dtid.xy] = float4(0, 0, 0, 1);
		OutMoment[dtid.xy] = 0;
		OutEnv[dtid.xy] = 0.5;
		OutOffscreen[dtid.xy] = 0;
		OutShare[dtid.xy] = 0;
		return;
	}

	// Jitter the start per frame so the fixed sample count doesn't band.
	const float ign = frac(frac(52.9829189 * frac(dot(probePos, float2(0.06711056, 0.00583715)))) + (reversebits(FrameIndex & 3u) >> 30) * 0.25);
	const float jitter = frac(ign + j * 0.61803399);
	const float stepLen = IntervalLength / StepCount;
	const float3 rayStep = float3(NDCToViewMul * dir * RcpWorkSize, 0);
	const float minLength2 = viewZ * viewZ * 1e-6;

	// The reach widens toward the clipmap's edge, so where the probes fade out the screen trace takes over again.
	float screenReach2 = 1e30;
	[branch] if (InteriorEnabled && InteriorReach > 0)
	{
		const float fade = InteriorClipmapFade(FrameBuffer::ViewToWorld(P));
		screenReach2 = fade > 0 ? InteriorReach * InteriorReach / (fade * fade) : 1e30;
	}

	uint mask = 0;
	float3 light = 0;
	float4 moment = 0;
	float aoHidden = 0;
	[loop] for (uint s = 0; s < StepCount; ++s)
	{
		const float tLo = IntervalStart + s * stepLen;
		const float t = max(tLo + jitter * stepLen, 1.0);
		float2 samplePos = probePos + dir * t;
		if (any(samplePos < 0) || any(samplePos >= (float2)WorkSize))
			break;

		const uint2 samplePixel = (uint2)samplePos;
		if (all(samplePixel == probePixel))
			continue;

		const float4 sampleDN = DepthNormal[samplePixel];
		const float sampleZ = sampleDN.x;
		// Sky, and the first-person body or weapon seen from a world probe: neither blocks nor lights it.
		if (sampleZ > 1e6 || (sampleZ < kFirstPersonDepth && !firstPerson))
			continue;

		float3 S = WorkToViewPosition(samplePixel + 0.5, sampleZ);
		const float3 toSample = S - P;
		const float distance2 = dot(toSample, toSample);
		if (distance2 > screenReach2)
			continue;

		const float slope = dot(DepthSlope[samplePixel], dir);
		const float2 limit = float2(1.0 / kPatchDepthRatio - 1.0, kPatchDepthRatio - 1.0) / (abs(slope) < 1e-6 ? 1e-6 : slope);
		const float2 reach = clamp(float2(tLo - t, max(tLo + stepLen - t, 0.0)), min(limit.x, limit.y), max(limit.x, limit.y));
		const float3 nearEnd = (S + reach.x * sampleZ * rayStep) / (1.0 + slope * reach.x);
		const float3 farEnd = (S + reach.y * sampleZ * rayStep) / (1.0 + slope * reach.y);

		// Elevation from the normal, 0..1 over the visible half (cos 1 -> 0, cos 0 -> 1).
		const float4 e = float4(
			Elevation(nearEnd - P, N, minLength2),
			Elevation(farEnd - P, N, minLength2),
			Elevation(nearEnd + normalize(nearEnd) * Thickness - P, N, minLength2),
			Elevation(farEnd + normalize(farEnd) * Thickness - P, N, minLength2));
		const float eSample = Elevation(toSample, N, minLength2);
		uint bits = ElevationBits(min(min(max(e.x, eSample), e.y), min(max(e.z, eSample), e.w)), max(max(e.x, e.y), max(e.z, e.w))) & ~mask;
		if (bits == 0)
			continue;

		const float weight = CosineWeight(bits);
		// Mip from the width of this direction's cone at distance t, so the lookup covers the
		// footprint the ray stands for whatever the step count.
		float mip = log2(max(t * Math::TAU / dirCount, 1.0));
		float4 filtered = Radiance.SampleLevel(samplerLinearClamp, samplePos * RcpTextureSize, mip);
		float3 L = filtered.rgb / max(filtered.a, 1e-3);
		// Firefly guard: a few rays hitting a fire or the sun's highlight would otherwise dominate
		// a probe and show as a speckled grid. Compress luminance above kMaxSampleLuminance.
		float lum = dot(L, float3(0.2126, 0.7152, 0.0722));
		L *= kMaxSampleLuminance / max(lum, kMaxSampleLuminance);

		const float facesProbe = saturate(0.5 - 10.0 * dot(sampleDN.yzw, toSample) * rsqrt(max(distance2, 1e-8)));
		light += L * weight * facesProbe;
		moment += float4(toSample * rsqrt(max(distance2, 1e-8)), 1.0) * (min(lum, kMaxSampleLuminance) * facesProbe * countbits(bits) / 32.0);
		aoHidden += 2.0 * weight * saturate(1.0 - distance2 / (AORadius * AORadius));
		mask |= bits;
	}

	const float transmittance = 1.0 - 2.0 * CosineWeight(mask);
	float3 merged = light;
	float visibility = saturate(1.0 - aoHidden);
	const bool traceAmbient = AmbientAmount > 0;
	float4 env = 0.5;
	float share = 0;

	if (CascadeIndex + 1 < CascadeCount) {
		// Parent probes are twice as far apart and have four directions per direction here.
		const uint parentTile = tile * 2;
		float2 parentSize;
		Parent.GetDimensions(parentSize.x, parentSize.y);
		float2 parentGrid = probePos / (ProbeSpacing * 2) - 0.5;
		int2 base = (int2)floor(parentGrid);
		float2 f = parentGrid - base;

		float4 acc = 0;
		float4 plain = 0;
		float4 accMoment = 0;
		float4 plainMoment = 0;
		float4 accEnv = 0;
		float4 plainEnv = 0;
		float accShare = 0;
		float plainShare = 0;
		float wsum = 0;
		[unroll] for (uint k = 0; k < 4; ++k)
		{
			const int2 pp = clamp(base + int2(k & 1, k >> 1), 0, (int2)ParentProbes - 1);
			float w = ((k & 1) ? f.x : 1 - f.x) * ((k >> 1) ? f.y : 1 - f.y);
			float4 sum, sumMoment, sumEnv;
			float sumShare, affinity;
			ReadParent(pp, local, parentTile, parentSize, traceAmbient, P, N, viewZ, sum, sumMoment, sumEnv, sumShare, affinity);
			plain += w * sum;
			plainMoment += w * sumMoment;
			plainEnv += w * sumEnv;
			plainShare += w * sumShare;
			w *= affinity;
			acc += w * sum;
			accMoment += w * sumMoment;
			accEnv += w * sumEnv;
			accShare += w * sumShare;
			wsum += w;
		}
		// The four nearest parents all sit on another surface (a railing post or pillar in front of a
		// wall): look one ring further out for parents on this one before falling back to the plain
		// blend, which would hand this probe the light of whatever is in front.
		[branch] if (wsum < kParentRingThreshold)
		{
			[loop] for (uint k = 0; k < 16; ++k)
			{
				const int2 offset = int2(k & 3, k >> 2) - 1;
				const int2 pp = base + offset;
				if (all(offset >= 0 && offset <= 1) || any(pp < 0) || any(pp >= (int2)ParentProbes))
					continue;
				float4 sum, sumMoment, sumEnv;
				float sumShare, affinity;
				ReadParent(pp, local, parentTile, parentSize, traceAmbient, P, N, viewZ, sum, sumMoment, sumEnv, sumShare, affinity);
				const float2 d = (float2)pp - parentGrid;
				const float w = kParentRingWeight * rcp(1.0 + dot(d, d)) * affinity;
				acc += w * sum;
				accMoment += w * sumMoment;
				accEnv += w * sumEnv;
				accShare += w * sumShare;
				wsum += w;
			}
		}
		acc = wsum > 1e-3 ? acc / wsum : plain;
		accMoment = wsum > 1e-3 ? accMoment / wsum : plainMoment;
		accEnv = wsum > 1e-3 ? accEnv / wsum : plainEnv;
		env = float4(transmittance * accEnv.rgb, accEnv.a);
		share = transmittance * (wsum > 1e-3 ? accShare / wsum : plainShare);

		merged += transmittance * acc.rgb;
		moment += (1.0 - countbits(mask) / 32.0) * accMoment;
		if (CascadeIndex + 1 < AOCascades)
			visibility *= acc.a;
	} else {
		const bool offscreen = InteriorEnabled || outdoorOffscreen;
		[branch] if (offscreen && mask != 0xFFFFFFFFu)
		{
			const uint open = ~mask;
			const float openShare = countbits(open) / 32.0;
			const float openCosine = CosineWeight(open);
			[branch] if (CascadeIndex == 0)
			{
				const float meanCosine = openCosine / openShare;
				const float3 direction = meanCosine * N + sqrt(saturate(1.0 - meanCosine * meanCosine)) * SliceTangent(P, N, rayStep);
				float3 L;
				[branch] if (InteriorEnabled && !OutdoorCacheActive)
					L = InteriorRadiance(P, N, direction);
				else {
					L = outdoorOffscreen ? OffscreenRadiance(P, N, direction, max(Math::TAU / dirCount, openShare * Math::HALF_PI)) : 0;
					if (OutdoorCacheActive)
						L += InteriorRadiance(P, N, direction);
				}
				merged += openCosine * L;
				moment += float4(direction, 1.0) * (dot(L, kLuminance) * openShare);
			}
			else share = openCosine;
		}
		[branch] if (outdoorOffscreen && CascadeIndex > 0)
		{
			const float3 direction = FrameBuffer::WorldToView(OctDecode((local + 0.5) / tile), false);
			OutOffscreen[dtid.xy] = TerrainLight(P, FrameBuffer::WorldToView(float3(0, 0, 1), false), direction, 3.5449077 / tile);
		}
		[branch] if (traceAmbient)
			env = TopEnvironment(P, N, rayStep, mask);
	}

	[branch] if (CascadeIndex == 0 && share > 1e-4)
	{
		const float meanCosine = 0.5 * (1.0 + sqrt(saturate(1.0 - 2.0 * share)));
		const float3 direction = meanCosine * N + sqrt(1.0 - meanCosine * meanCosine) * SliceTangent(P, N, rayStep);
		float3 L = 0;
		[branch] if (InteriorEnabled && !OutdoorCacheActive)
			L = InteriorRadiance(P, N, direction);
		else if (outdoorOffscreen)
		{
			const float4 field = OffscreenFieldAt(probePos, P, N, viewZ, direction);
			L = field.rgb;
			[branch] if (FarEnabled && field.a > 1e-3)
				L += field.a * FarLight(P, N, direction);
		}
		if (OutdoorCacheActive)
			L += InteriorRadiance(P, N, direction);
		merged += share * L;
		moment += float4(direction, 1.0) * (dot(L, kLuminance) * 2.0 * share);
	}

	OutCascade[dtid.xy] = float4(merged, visibility);
	OutShare[dtid.xy] = share;
	OutMoment[dtid.xy] = moment;
	OutEnv[dtid.xy] = env;
}
