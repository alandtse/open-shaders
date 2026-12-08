// Interior layer, step 4: trace an eighth of the probe clipmap through the surface cache and blend whole eight-update cycles.

#include "RadianceCascades/Common.hlsli"
#include "RadianceCascades/Interior.hlsli"

StructuredBuffer<uint> CacheKeys : register(t0);
StructuredBuffer<CacheBin> CacheBins : register(t1);

RWStructuredBuffer<ProbeRecord> Probes : register(u0);
RWStructuredBuffer<ProbeRecord> Cycles : register(u1);  // running mean of the current cycle; offset.x = updates in it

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

float ExitDistance(float3 origin, float3 dir, float3 invDir, int3 cell, float size)
{
	const float3 t = ((cell + (dir > 0 ? 1.0 : 0.0)) * size - origin) * invDir;
	return min(t.x, min(t.y, t.z));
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
			const uint crossed = LiveBin(bin) ? ((bin.state >> 16) | (bin.state >> 24)) & 0xFFu & range : 0u;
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
		if (LiveBin(bin)) {
			sum += abs(dir[axis]) * UnpackRadiance(bin.radiance);
			weight += abs(dir[axis]);
		}
	}
	radiance = weight > 0 ? sum / weight : 0;
	return weight > 0 ? kFront : kMiss;
}

float3 WiderFace(uint level, int3 cell, uint face, float3 fallback)
{
	const int index = FindCacheSlot(CacheKeys, level, cell);
	if (index < 0)
		return fallback;
	const CacheBin bin = CacheBins[(uint)index * kCacheFaces + face];
	return LiveBin(bin) ? UnpackRadiance(bin.radiance) : fallback;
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
				if (FindCacheSlot(CacheKeys, level + 1, parent) < 0) {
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
		const int index = FindCacheSlot(CacheKeys, level, cell);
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
					const int wide = FindCacheSlot(CacheKeys, 2, cell >> 2);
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

static const uint kRaysPerProbe = 6 * kRaysPerFace;
static const uint kProbesPerGroup = 8;  // a 2x2x2 block of the probes updated this frame

// One thread per ray; the probe's first thread folds the rays into its record.
groupshared float4 gHit[kProbesPerGroup * kRaysPerProbe];  // radiance (0 for a back hit), distance
groupshared float4 gDir[kProbesPerGroup * kRaysPerProbe];  // direction, hit kind

[numthreads(kProbesPerGroup * kRaysPerProbe, 1, 1)] void main(uint3 gid : SV_GroupID, uint gi : SV_GroupIndex) {
	// An eighth of the probes per frame, interleaved so every region updates at the same rate.
	const uint local = gi / kRaysPerProbe;
	const uint parity = FrameIndex & 7u;
	const uint3 dtid = (gid * 2 + uint3(local & 1u, (local >> 1) & 1u, local >> 2)) * 2 + uint3(parity & 1u, (parity >> 1) & 1u, parity >> 2);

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
	// Both rings step through eight bit-reversed angles, phase-offset per probe.
	const uint phase = ((FrameIndex >> 3) + CacheHash(tag)) & 7u;
	const float spin = (reversebits(phase) >> 29) / 8.0;
	{
		const uint ray = gi - local * kRaysPerProbe;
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
		gHit[gi] = float4(kind == kBack ? 0.0 : L, distance);
		gDir[gi] = float4(dir, kind);
	}
	GroupMemoryBarrierWithGroupSync();
	if (gi != local * kRaysPerProbe)
		return;

	float3 faces[6] = { float3(0, 0, 0), float3(0, 0, 0), float3(0, 0, 0), float3(0, 0, 0), float3(0, 0, 0), float3(0, 0, 0) };
	float seen[6] = { 0, 0, 0, 0, 0, 0 };
	float reach[6] = { 0, 0, 0, 0, 0, 0 };
	uint backHits = 0;
	float closestBack = 1e30, closestFront = 1e30, farthest = -1.0;
	float3 closestBackDir = 0, closestFrontDir = 0, farthestDir = 0;
	[unroll] for (uint f = 0; f < 6; ++f)
	{
		[unroll] for (uint k = 0; k < kRaysPerFace; ++k)
		{
			const uint ray = gi + f * kRaysPerFace + k;
			const float4 hit = gHit[ray];
			const float4 traced = gDir[ray];
			const float3 dir = traced.xyz;
			const float distance = hit.w;
			const bool back = (uint)traced.w == kBack;
			faces[f] += hit.rgb;
			seen[f] += back ? 0.0 : 1.0;
			reach[f] += distance * dot(dir, kFaces[f]) / kRaysPerFace;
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
	}

	[unroll] for (uint face = 0; face < 6; ++face)
		faces[face] = seen[face] > 0 ? faces[face] / seen[face] : (keep ? RecordFace(old, face) : 0.0);

	// Fully valid while at most a twelfth of the rays reach a surface from behind, invalid from a quarter.
	float valid = saturate(1.5 - backHits / (float)kRaysPerFace);

	// Selects rather than branches keep the arrays in registers.
	const ProbeRecord cycle = Cycles[index];
	const uint done = keep && phase != 0 && cycle.tag == tag ? min(cycle.offset.x, 7u) : 0u;
	const float share = 1.0 / (done + 1.0);
	valid = done > 0 ? lerp(cycle.valid, valid, share) : valid;
	[unroll] for (uint c = 0; c < 6; ++c)
	{
		faces[c] = done > 0 ? lerp(RecordFace(cycle, c), faces[c], share) : faces[c];
		reach[c] = done > 0 ? lerp(RecordReach(cycle, c), reach[c], share) : reach[c];
	}
	// offset.y of the running record: closest front hit of the cycle (half) and its back-hit count
	const float cycleClosest = min(done > 0 ? f16tof32(cycle.offset.y & 0xFFFFu) : 65504.0, min(closestFront, 65504.0));
	const uint cycleBack = (done > 0 ? cycle.offset.y >> 16 : 0u) + backHits;
	ProbeRecord running = PackFaces(faces, reach, tag, valid, 0.0, false);
	running.offset = uint2(done + 1u, f32tof16(cycleClosest) | (cycleBack << 16));
	Cycles[index] = running;

	// Relocation follows the whole cycle, as the light does: one rotation alone sees a different closest surface.
	const bool cycleEnd = phase == 7u;
	const bool buried = cycleEnd && backHits > 0 && cycleBack * 4 > 6 * kRaysPerFace * (done + 1u);
	const bool tooClose = cycleEnd && !buried && cycleClosest < kMinFront && closestFront < 1e29 && dot(closestFrontDir, farthestDir) <= 0;
	const bool drift = cycleEnd && !buried && cycleClosest > kMinFront + kReturnMargin && dot(offset, offset) > 1e-4;
	float3 next = offset;
	next += buried ? closestBackDir * (closestBack + 0.5 * kMinFront) : 0.0;
	next += tooClose ? farthestDir * min(farthest, kRelocateStep) : 0.0;
	next -= drift ? offset * rsqrt(max(dot(offset, offset), 1e-8)) * min(cycleClosest - kMinFront - kReturnMargin, length(offset)) : 0.0;
	next = dot(next, next) > kMaxProbeOffset * kMaxProbeOffset ? offset : next;
	// only leaving geometry makes the old light wrong; a step along open space keeps it
	const bool moved = buried && length(next - offset) > kRestartDistance;

	// InteriorBlend is the share replaced per update; a whole cycle replaces eight updates' worth.
	const float blend = phase == 7u ? 1.0 - pow(1.0 - InteriorBlend, 8.0) : 0.0;
	valid = keep ? lerp(old.valid, valid, blend) : valid;
	[unroll] for (uint g = 0; g < 6; ++g)
	{
		faces[g] = keep ? lerp(RecordFace(old, g), faces[g], blend) : faces[g];
		reach[g] = keep ? lerp(RecordReach(old, g), reach[g], blend) : reach[g];
	}
	Probes[index] = PackFaces(faces, reach, tag, valid, next, moved);
}
