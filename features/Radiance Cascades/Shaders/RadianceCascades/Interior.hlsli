// Interior layer shared definitions: a sparse world-space surface cache kept in hash tables
// (one per cell size), and a camera-following clipmap of probes that gather from it.
// Mirrors the constants in RadianceCascades.h (kInterior*).

#ifndef RC_INTERIOR_HLSLI
#define RC_INTERIOR_HLSLI

static const uint kCacheLevels = 3;
static const uint kCacheSlots = 1u << 15;  // per level
static const float kCacheCellSize[3] = { 32.0, 128.0, 512.0 };
static const uint kCacheMaxProbe = 8;       // linear-probing steps before giving up
static const float kCacheEvictFrames = 900.0;  // a cell unseen this long is dropped
static const float kCacheFixedScale = 1024.0;  // radiance -> fixed point for atomic accumulation

static const uint kProbeDim = 32;      // probes per axis
static const float kProbeSpacing = 64.0;

struct CacheAccum
{
	uint r, g, b, count;
};

struct CacheEntry
{
	float3 radiance;
	float age;  // frames since a pixel last landed in the cell; >= kCacheEvictFrames is empty
};

// Six faces of three channels as halves, plus the world index the record belongs to.
struct ProbeRecord
{
	uint4 a, b, c;  // faces +X -X +Y -Y +Z -Z, rgb halves packed two per uint (18 of 24 halves used)
	uint tag;       // packed world index + 1; 0 = never written
	uint3 _pad;
};

// Cell key for an absolute world position at a level. Coordinates wrap at 1024 cells, which only
// aliases cells tens of thousands of units apart. Bit 30 keeps a valid key from ever being 0.
uint CacheKey(int3 cell)
{
	uint3 c = (uint3)cell & 1023u;
	return c.x | (c.y << 10) | (c.z << 20) | (1u << 30);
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

#endif
