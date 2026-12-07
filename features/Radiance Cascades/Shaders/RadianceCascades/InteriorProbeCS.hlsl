// Interior layer, step 3: update an eighth of the probe clipmap. Each probe traces eight rays per
// ambient-cube face through the surface cache and blends what they hit into its record. Rays walk
// the cache cell by cell: fine cells near the probe, tested against the slabs their surfaces occupy,
// coarser cells further out; empty coarse cells are skipped whole. A hit takes its radiance from the
// cache level whose cells match the width of the ray's cone there. A ray that reaches a surface from
// behind is left out of its face's average and counts against the probe's validity.
// Each face also keeps its reach (free distance along its axis), and probes relocate out of walls as in DDGI.
// A probe whose texel now belongs to a different world position (the clipmap scrolled) starts over
// instead of blending.

#include "RadianceCascades/Common.hlsli"
#include "RadianceCascades/Interior.hlsli"

StructuredBuffer<uint> CacheKeys : register(t0);
StructuredBuffer<CacheBin> CacheBins : register(t1);

RWStructuredBuffer<ProbeRecord> Probes : register(u0);

static const uint kMaxIterations = 64;
static const float kFineReach = 768.0;  // level 0 up to here
static const float kMidReach = 1792.0;  // level 1 up to here
static const float kRayReach = 3328.0;
static const float kStepBias = 0.5;
static const float kConeSpread = 0.87;  // width per unit distance of the patch a hit is averaged over: the cone of one ray in 24, wider than each traced ray so hits stay smooth
static const uint kRaysPerFace = 8;
// Two rings of four rays, at 30 and 60 degrees off the face axis: the mid-points of two equal shares
// of a cosine-weighted hemisphere. Tangent of each ring's tilt; the second ring sits an eighth of a turn round.
static const float kRingTilt[2] = { 0.57735027, 1.7320508 };

static const uint kMiss = 0;
static const uint kFront = 1;
static const uint kBack = 2;

static const float kMinFront = 0.25 * kProbeSpacing;         // closest a probe may sit to a surface it faces
static const float kReturnMargin = 0.25 * kProbeSpacing;     // room past kMinFront before a probe drifts back to its centre
static const float kRelocateStep = 0.25 * kProbeSpacing;     // furthest a probe moves toward open space per update
static const float kRestartDistance = 0.25 * kProbeSpacing;  // a move this long starts the probe's history over

int FindSlot(uint level, int3 cell)
{
	const uint key = CacheKey(cell);
	uint slot = CacheHash(key);
	[loop] for (uint i = 0; i < kCacheMaxProbe; ++i, slot = (slot + 1) & (kCacheSlots - 1))
	{
		const uint index = level * kCacheSlots + slot;
		const uint stored = CacheKeys[index];
		if (stored == key)
			return (int)index;
		if (stored == 0u)
			return -1;
	}
	return -1;
}

float ExitDistance(float3 origin, float3 dir, float3 invDir, int3 cell, float size)
{
	const float3 t = ((cell + (dir > 0 ? 1.0 : 0.0)) * size - origin) * invDir;
	return min(t.x, min(t.y, t.z));
}

bool Live(CacheBin bin)
{
	return (bin.state & 0xFFFFu) < kCacheEvictAge;
}

uint HitFine(uint index, int3 cell, float3 origin, float3 dir, float3 invDir, float tIn, float tOut, out float3 radiance, out float nearest, out uint face)
{
	const float size = kCacheCellSize[0];
	radiance = 0;
	face = 0;
	uint kind = kMiss;
	nearest = 1e30;
	[unroll] for (uint axis = 0; axis < 3; ++axis)
	{
		const float2 u = (origin[axis] + dir[axis] * float2(tIn, tOut)) / size - cell[axis];
		const uint lo = (uint)clamp(min(u.x, u.y) * kCacheSlabs, 0.0, kCacheSlabs - 1.0);
		const uint hi = (uint)clamp(max(u.x, u.y) * kCacheSlabs, 0.0, kCacheSlabs - 1.0);
		const uint range = ((2u << hi) - 1u) & ~((1u << lo) - 1u);
		const uint frontSide = dir[axis] > 0 ? 1 : 0;
		[unroll] for (uint order = 0; order < 2; ++order)
		{
			const uint side = order == 0 ? frontSide : 1 - frontSide;
			const CacheBin bin = CacheBins[index * kCacheFaces + axis * 2 + side];
			const uint crossed = Live(bin) ? ((bin.state >> 16) | (bin.state >> 24)) & 0xFFu & range : 0u;
			if (crossed != 0u) {
				const uint slab = dir[axis] > 0 ? firstbitlow(crossed) : firstbithigh(crossed);
				const float t = clamp(((cell[axis] + (slab + 0.5) / kCacheSlabs) * size - origin[axis]) * invDir[axis], tIn, tOut);
				if (t < nearest) {
					nearest = t;
					kind = order == 0 ? kFront : kBack;
					radiance = order == 0 ? UnpackRadiance(bin.radiance) : 0;
					face = axis * 2 + side;
				}
			}
		}
	}
	return kind;
}

uint HitCoarse(uint index, float3 dir, out float3 radiance)
{
	float3 sum = 0;
	float weight = 0;
	[unroll] for (uint axis = 0; axis < 3; ++axis)
	{
		const CacheBin bin = CacheBins[index * kCacheFaces + axis * 2 + (dir[axis] > 0 ? 1 : 0)];
		if (Live(bin)) {
			sum += abs(dir[axis]) * UnpackRadiance(bin.radiance);
			weight += abs(dir[axis]);
		}
	}
	radiance = weight > 0 ? sum / weight : 0;
	return weight > 0 ? kFront : kMiss;
}

float3 WiderFace(uint level, int3 cell, uint face, float3 fallback)
{
	const int index = FindSlot(level, cell);
	if (index < 0)
		return fallback;
	const CacheBin bin = CacheBins[(uint)index * kCacheFaces + face];
	return Live(bin) ? UnpackRadiance(bin.radiance) : fallback;
}

float3 Footprint(float3 fine, int3 cell, uint face, float t)
{
	const float lod = min(0.5 * log2(max(kConeSpread * t / kCacheCellSize[0], 1.0)), 2.0);
	if (lod <= 0.0)
		return fine;
	const float3 mid = WiderFace(1, cell >> 2, face, fine);
	if (lod <= 1.0)
		return lerp(fine, mid, lod);
	return lerp(mid, WiderFace(2, cell >> 4, face, mid), lod - 1.0);
}

uint Trace(float3 origin, float3 dir, out float3 radiance, out float distance)
{
	radiance = 0;
	distance = kRayReach;
	dir = abs(dir) < 1e-4 ? 1e-4 : dir;
	const float3 invDir = 1.0 / dir;

	float t = 0;
	uint knownLevel = kCacheLevels;
	int3 knownParent = 0;
	[loop] for (uint i = 0; i < kMaxIterations && t < kRayReach; ++i)
	{
		const uint level = t < kFineReach ? 0 : (t < kMidReach ? 1 : 2);
		const float3 p = origin + dir * (t + kStepBias);
		if (level < 2) {
			const float parentSize = kCacheCellSize[level + 1];
			const int3 parent = (int3)floor(p / parentSize);
			if (knownLevel != level || any(knownParent != parent)) {
				if (FindSlot(level + 1, parent) < 0) {
					t = max(ExitDistance(origin, dir, invDir, parent, parentSize), t + kStepBias);
					continue;
				}
				knownLevel = level;
				knownParent = parent;
			}
		}

		const float size = kCacheCellSize[level];
		const int3 cell = (int3)floor(p / size);
		const float tOut = max(ExitDistance(origin, dir, invDir, cell, size), t + kStepBias);
		const int index = FindSlot(level, cell);
		if (index >= 0) {
			uint kind;
			float tHit = t;
			if (level == 0) {
				uint face;
				kind = HitFine((uint)index, cell, origin, dir, invDir, t, tOut, radiance, tHit, face);
				if (kind == kFront)
					radiance = Footprint(radiance, cell, face, tHit);
			} else {
				kind = HitCoarse((uint)index, dir, radiance);
				if (kind != kMiss && level == 1) {
					const int wide = FindSlot(2, cell >> 2);
					float3 wideRadiance;
					if (wide >= 0 && HitCoarse((uint)wide, dir, wideRadiance) != kMiss)
						radiance = wideRadiance;
				}
			}
			if (kind != kMiss) {
				distance = tHit;
				return kind;
			}
		}
		t = tOut;
	}
	return kMiss;
}

ProbeRecord PackFaces(float3 faces[6], float reach[6], uint tag, float valid, float3 offset, bool moved)
{
	uint words[12];
	[unroll] for (uint i = 0; i < 12; ++i)
		words[i] = 0;
	[unroll] for (uint f = 0; f < 6; ++f)
	{
		[unroll] for (uint k = 0; k < 3; ++k)
		{
			const uint h = f * 3 + k;
			const uint v = f32tof16(faces[f][k]);
			words[h >> 1] |= (h & 1) ? (v << 16) : v;
		}
		const uint h = 18 + f;
		const uint v = f32tof16(reach[f]);
		words[h >> 1] |= (h & 1) ? (v << 16) : v;
	}
	ProbeRecord r;
	r.a = uint4(words[0], words[1], words[2], words[3]);
	r.b = uint4(words[4], words[5], words[6], words[7]);
	r.c = uint4(words[8], words[9], words[10], words[11]);
	r.tag = tag;
	r.valid = valid;
	const uint3 o = f32tof16(offset);
	r.offset = uint2(o.x | (o.y << 16), o.z | (moved ? 1u << 16 : 0u));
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

	const uint index = ClipmapLinear(dtid);
	const ProbeRecord old = Probes[index];
	const bool same = old.tag == tag;
	const bool keep = same && !RecordMoved(old);
	const float3 offset = same ? RecordOffset(old) : 0.0;
	const float3 originWS = (wi + 0.5) * kProbeSpacing + offset;

	static const float3 kFaces[6] = { float3(1, 0, 0), float3(-1, 0, 0), float3(0, 1, 0), float3(0, -1, 0), float3(0, 0, 1), float3(0, 0, -1) };
	// Each update turns both rings within their quarter turn, through eight evenly spaced angles in
	// bit-reversed order: an exact period, so the blended probe does not slowly rotate with the sequence.
	const float spin = (reversebits((FrameIndex >> 3) & 7u) >> 29) / 8.0;
	float3 faces[6] = { float3(0, 0, 0), float3(0, 0, 0), float3(0, 0, 0), float3(0, 0, 0), float3(0, 0, 0), float3(0, 0, 0) };
	float seen[6] = { 0, 0, 0, 0, 0, 0 };
	float reach[6] = { 0, 0, 0, 0, 0, 0 };
	uint backHits = 0;
	float closestBack = 1e30, closestFront = 1e30, farthest = -1.0;
	float3 closestBackDir = 0, closestFrontDir = 0, farthestDir = 0;
	[loop] for (uint ray = 0; ray < 6 * kRaysPerFace; ++ray)
	{
		const uint f = ray / kRaysPerFace;
		const uint ring = (ray >> 2) & 1;
		const float3 n = kFaces[f];
		const float3 u = abs(n.z) > 0.5 ? float3(1, 0, 0) : float3(0, 0, 1);
		const float3 tu = normalize(cross(n, u));
		const float3 tv = cross(n, tu);
		const float a = (spin + (ray & 3) + 0.5 * ring) * (Math::TAU / 4.0);
		const float3 dir = normalize(n + kRingTilt[ring] * (cos(a) * tu + sin(a) * tv));
		float3 L;
		float distance;
		const uint kind = Trace(originWS, dir, L, distance);
		const bool back = kind == kBack;
		faces[f] += back ? 0.0 : L;
		seen[f] += back ? 0.0 : 1.0;
		reach[f] += distance * dot(dir, n) / kRaysPerFace;
		backHits += back ? 1u : 0u;
		if (back && distance < closestBack) {
			closestBack = distance;
			closestBackDir = dir;
		}
		if (!back && distance < closestFront) {
			closestFront = distance;
			closestFrontDir = dir;
		}
		if (!back && distance > farthest) {
			farthest = distance;
			farthestDir = dir;
		}
	}

	float3 next = offset;
	if (backHits * 4 > 6 * kRaysPerFace)
		next += closestBackDir * (closestBack + 0.5 * kMinFront);
	else if (closestFront < kMinFront) {
		if (dot(closestFrontDir, farthestDir) <= 0)
			next += farthestDir * min(farthest, kRelocateStep);
	} else if (closestFront > kMinFront + kReturnMargin && dot(offset, offset) > 1e-4)
		next -= normalize(offset) * min(closestFront - kMinFront - kReturnMargin, length(offset));
	if (dot(next, next) > kMaxProbeOffset * kMaxProbeOffset)
		next = offset;
	const bool moved = length(next - offset) > kRestartDistance;
	[unroll] for (uint face = 0; face < 6; ++face)
		faces[face] = seen[face] > 0 ? faces[face] / seen[face] : (keep ? RecordFace(old, face) : 0.0);

	// Fully valid while at most a twelfth of the rays reach a surface from behind, invalid from a quarter.
	float valid = saturate(1.5 - backHits / (float)kRaysPerFace);
	if (keep) {
		valid = lerp(old.valid, valid, InteriorBlend);
		[unroll] for (uint f = 0; f < 6; ++f)
		{
			faces[f] = lerp(RecordFace(old, f), faces[f], InteriorBlend);
			reach[f] = lerp(RecordReach(old, f), reach[f], InteriorBlend);
		}
	}
	Probes[index] = PackFaces(faces, reach, tag, valid, next, moved);
}
