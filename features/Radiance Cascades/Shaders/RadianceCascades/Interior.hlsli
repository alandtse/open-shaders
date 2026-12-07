// Interior layer shared definitions: a sparse world-space surface
// cache kept in hash tables (one per cell size, six orientation bins per cell), and a camera-following
// clipmap of probes that trace it. Mirrors the constants in RadianceCascades.h (kInterior*).

#ifndef RC_INTERIOR_HLSLI
#define RC_INTERIOR_HLSLI

static const uint kCacheLevels = 3;
static const uint kCacheSlots = 1u << 15;  // per level
static const float kCacheCellSize[3] = { 32.0, 128.0, 512.0 };
static const float kCacheRange[3] = { 2560.0, 6144.0, 6144.0 };  // view depth within which a level takes pixels; probes never read past about 4500 units
static const uint kCacheMaxProbe = 16;                           // linear-probing steps before giving up
static const uint kCacheFaces = 6;                               // orientation bins per cell: +X -X +Y -Y +Z -Z
static const uint kCacheSlabs = 8;                               // slices of a cell along a bin's axis
static const uint kCacheEvictAge = 900;                          // a bin unseen this many frames is dropped
static const uint kCacheSeeThroughAge = 30;                      // frames a bin ages per frame the camera sees through its cell
static const uint kCacheTombstone = 0x80000000u;                 // key of a dropped cell; keeps probing chains intact
static const float kCacheFixedScale = 1024.0;                    // radiance -> fixed point for atomic accumulation

static const uint kProbeDim = 32;  // probes per axis
static const float kProbeSpacing = 64.0;

struct CacheAccum
{
	uint r, g, b, count;
};

struct CacheBin
{
	uint radiance;  // RGB9E5
	uint state;     // bits 0-15 frames since last seen, 16-23 slabs seen this generation, 24-31 slabs of the last one
};

// Six faces of three channels as halves, each face's reach, and the world index the record belongs to.
struct ProbeRecord
{
	uint4 a, b, c;  // faces +X -X +Y -Y +Z -Z: rgb halves 0-17, then the six reaches 18-23 (c.yzw), two per uint
	uint tag;       // packed world index + 1; 0 = never written
	float valid;    // 0 when the probe sits behind surfaces
	uint2 offset;   // relocation from the cell centre as xyz halves; top half 1 after a far move (history restarts)
};

uint PackRadiance(float3 rgb)
{
	rgb = clamp(rgb, 0.0, 65408.0);
	const float peak = max(rgb.r, max(rgb.g, rgb.b));
	float exponent = max(-16.0, floor(log2(max(peak, 1e-20)))) + 1.0;
	float scale = exp2(9.0 - exponent);
	if (round(peak * scale) >= 512.0) {
		exponent += 1.0;
		scale *= 0.5;
	}
	const uint3 mantissa = (uint3)round(rgb * scale);
	return mantissa.r | (mantissa.g << 9) | (mantissa.b << 18) | (((uint)(exponent + 15.0)) << 27);
}

float3 UnpackRadiance(uint packed)
{
	const float3 mantissa = float3(packed & 511u, (packed >> 9) & 511u, (packed >> 18) & 511u);
	return mantissa * exp2((float)(packed >> 27) - 24.0);
}

// Cell key for an absolute world position at a level. Coordinates wrap at 1024 cells, which only
// aliases cells tens of thousands of units apart. Bit 30 keeps a valid key from ever being 0.
uint CacheKey(int3 cell)
{
	uint3 c = (uint3)cell & 1023u;
	return c.x | (c.y << 10) | (c.z << 20) | (1u << 30);
}

// The cell a key names, taken as the one nearest to nearCell.
int3 CacheCell(uint key, int3 nearCell)
{
	const int3 stored = int3(key & 1023u, (key >> 10) & 1023u, (key >> 20) & 1023u);
	return nearCell + ((stored - nearCell + 512) & 1023) - 512;
}

uint CacheHash(uint key)
{
	key ^= key >> 16;
	key *= 0x7feb352du;
	key ^= key >> 15;
	key *= 0x846ca68bu;
	key ^= key >> 16;
	return key & (kCacheSlots - 1);
}

bool LiveBin(CacheBin bin)
{
	return (bin.state & 0xFFFFu) < kCacheEvictAge;
}

// Slot index (level * kCacheSlots + slot) holding cell at level, or -1 when the cell is not cached.
int FindCacheSlot(StructuredBuffer<uint> keys, uint level, int3 cell)
{
	const uint key = CacheKey(cell);
	uint slot = CacheHash(key);
	[loop] for (uint i = 0; i < kCacheMaxProbe; ++i, slot = (slot + 1) & (kCacheSlots - 1))
	{
		const uint index = level * kCacheSlots + slot;
		const uint stored = keys[index];
		if (stored == key)
			return (int)index;
		if (stored == 0u)
			return -1;
	}
	return -1;
}

uint PackWorldIndex(int3 wi)
{
	uint3 c = (uint3)wi & 1023u;
	return (c.x | (c.y << 10) | (c.z << 20)) + 1u;
}

// World probe index held by clipmap texel t this frame: the one in [base, base + kProbeDim)
// congruent to t (kProbeDim is a power of two, so the mask is a non-negative modulus).
int3 ClipmapWorldIndex(uint3 t, int3 base)
{
	return base + (((int3)t - base) & (int)(kProbeDim - 1));
}

uint ClipmapLinear(uint3 t)
{
	return t.x + kProbeDim * (t.y + kProbeDim * t.z);
}

// 1 where the probe clipmap is settled around a camera-relative world position, falling to 0 over the
// two probe spacings before its edge, where probes are still converging after a scroll.
float InteriorClipmapFade(float3 positionWS)
{
	const float3 d = abs(positionWS);
	const float halfSpan = kProbeSpacing * kProbeDim * 0.5;
	return saturate((halfSpan - 2.0 * kProbeSpacing - max(d.x, max(d.y, d.z))) / (2.0 * kProbeSpacing));
}

// Half h (0-23) of a probe record's packed words.
float RecordHalf(ProbeRecord r, uint h)
{
	const uint words[12] = { r.a.x, r.a.y, r.a.z, r.a.w, r.b.x, r.b.y, r.b.z, r.b.w, r.c.x, r.c.y, r.c.z, r.c.w };
	const uint w = words[h >> 1];
	return f16tof32((h & 1) ? (w >> 16) : (w & 0xFFFF));
}

float3 RecordFace(ProbeRecord r, uint f)
{
	return float3(RecordHalf(r, f * 3), RecordHalf(r, f * 3 + 1), RecordHalf(r, f * 3 + 2));
}

// Mean distance face f's rays travel along its axis before reaching a surface.
float RecordReach(ProbeRecord r, uint f)
{
	return RecordHalf(r, 18 + f);
}

float3 RecordOffset(ProbeRecord r)
{
	return f16tof32(uint3(r.offset.x & 0xFFFF, r.offset.x >> 16, r.offset.y & 0xFFFF));
}

bool RecordMoved(ProbeRecord r)
{
	return (r.offset.y >> 16) != 0;
}

static const float kMaxProbeOffset = 0.45 * kProbeSpacing;        // relocation stays within this distance of the cell centre
static const float kOffsetScale = 127.0 / (0.5 * kProbeSpacing);  // offset -> signed 8 bits in the published probe info

// Published per-probe word: validity in bits 0-7, the offset's x, y, z as signed bytes above it.
uint PackProbeState(float valid, float3 offset)
{
	const uint3 o = (uint3)(int3)round(clamp(offset * kOffsetScale, -127.0, 127.0)) & 0xFFu;
	return (uint)round(saturate(valid) * 255.0) | (o.x << 8) | (o.y << 16) | (o.z << 24);
}

void UnpackProbeState(uint packed, out float valid, out float3 offset)
{
	valid = (packed & 0xFFu) / 255.0;
	offset = (float3)((int3)(packed.xxx << uint3(16, 8, 0)) >> 24) / kOffsetScale;
}

#endif
