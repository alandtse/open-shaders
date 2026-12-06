// Interior layer, step 3: update an eighth of the probe clipmap. Each probe traces four rays per
// ambient-cube face through the surface cache (fine cells near the probe, coarser further out)
// and blends what they hit into its record. A probe whose texel now belongs to a different world
// position (the clipmap scrolled) starts over instead of blending.

#include "RadianceCascades/Common.hlsli"
#include "RadianceCascades/Interior.hlsli"

StructuredBuffer<uint> CacheKeys : register(t0);
StructuredBuffer<CacheEntry> CacheEntries : register(t1);

RWStructuredBuffer<ProbeRecord> Probes : register(u0);

static const uint kRaySteps = 24;
static const float kRayStart = 16.0;
static const float kRayGrowth = 1.25;  // 16 * 1.25^24 ~ 3000 units of reach

// Radiance of the cached surface at posWS, searching the level suited to distance t; false on a miss.
bool LookupCache(float3 posWS, float t, out float3 radiance)
{
	const uint level = t < 256.0 ? 0 : (t < 1024.0 ? 1 : 2);
	const uint key = CacheKey((int3)floor(posWS / kCacheCellSize[level]));
	uint slot = CacheHash(key);
	radiance = 0;
	[loop] for (uint i = 0; i < kCacheMaxProbe; ++i, slot = (slot + 1) & (kCacheSlots - 1))
	{
		const uint index = level * kCacheSlots + slot;
		const uint stored = CacheKeys[index];
		if (stored == 0u)
			return false;
		if (stored == key) {
			const CacheEntry e = CacheEntries[index];
			radiance = e.radiance;
			return e.age < kCacheEvictFrames;
		}
	}
	return false;
}

float3 TraceRay(float3 originWS, float3 dir)
{
	float t = kRayStart;
	[loop] for (uint s = 0; s < kRaySteps; ++s)
	{
		float3 L;
		if (LookupCache(originWS + dir * t, t, L))
			return L;
		t *= kRayGrowth;
	}
	return 0;
}

float3 UnpackFace(ProbeRecord r, uint f)
{
	// Faces are stored as packed rgb halves: face f uses halves 3f..3f+2 of the 24 available.
	uint words[12] = { r.a.x, r.a.y, r.a.z, r.a.w, r.b.x, r.b.y, r.b.z, r.b.w, r.c.x, r.c.y, r.c.z, r.c.w };
	float3 c;
	[unroll] for (uint k = 0; k < 3; ++k)
	{
		uint h = f * 3 + k;
		uint w = words[h >> 1];
		c[k] = f16tof32((h & 1) ? (w >> 16) : (w & 0xFFFF));
	}
	return c;
}

ProbeRecord PackFaces(float3 faces[6], uint tag)
{
	uint words[12];
	[unroll] for (uint i = 0; i < 12; ++i)
		words[i] = 0;
	[unroll] for (uint f = 0; f < 6; ++f)
		[unroll] for (uint k = 0; k < 3; ++k)
		{
			uint h = f * 3 + k;
			uint v = f32tof16(faces[f][k]);
			words[h >> 1] |= (h & 1) ? (v << 16) : v;
		}
	ProbeRecord r;
	r.a = uint4(words[0], words[1], words[2], words[3]);
	r.b = uint4(words[4], words[5], words[6], words[7]);
	r.c = uint4(words[8], words[9], words[10], words[11]);
	r.tag = tag;
	r._pad = 0;
	return r;
}

[numthreads(4, 4, 4)] void main(uint3 dtid : SV_DispatchThreadID) {
	if (any(dtid >= kProbeDim))
		return;
	// An eighth of the probes per frame, interleaved so every region updates at the same rate.
	if (((dtid.x & 1) | ((dtid.y & 1) << 1) | ((dtid.z & 1) << 2)) != (FrameIndex & 7))
		return;

	const int3 base = InteriorBase;
	const int3 wi = ClipmapWorldIndex(dtid, base);
	const uint tag = PackWorldIndex(wi);
	const float3 originWS = (wi + 0.5) * kProbeSpacing;

	const uint index = ClipmapLinear(dtid);
	const ProbeRecord old = Probes[index];
	const bool keep = old.tag == tag;

	static const float3 kFaces[6] = { float3(1, 0, 0), float3(-1, 0, 0), float3(0, 1, 0), float3(0, -1, 0), float3(0, 0, 1), float3(0, 0, -1) };
	// Four rays per face, tilted 40 degrees off the axis and turned a little each update.
	const float spin = (FrameIndex >> 3) * 0.7548776662466927 * Math::TAU;
	float3 faces[6];
	[unroll] for (uint f = 0; f < 6; ++f)
	{
		const float3 n = kFaces[f];
		const float3 u = abs(n.z) > 0.5 ? float3(1, 0, 0) : float3(0, 0, 1);
		const float3 tu = normalize(cross(n, u));
		const float3 tv = cross(n, tu);
		float3 sum = 0;
		[unroll] for (uint r = 0; r < 4; ++r)
		{
			const float a = spin + r * (Math::TAU / 4.0);
			const float3 dir = normalize(n + 0.84 * (cos(a) * tu + sin(a) * tv));
			sum += TraceRay(originWS, dir);
		}
		const float3 fresh = sum * 0.25;
		faces[f] = keep ? lerp(UnpackFace(old, f), fresh, InteriorBlend) : fresh;
	}
	Probes[index] = PackFaces(faces, tag);
}
