#ifndef __RANDOM_DEPENDENCY_HLSL__
#define __RANDOM_DEPENDENCY_HLSL__

namespace Random
{

	// https://www.iryoku.com/next-generation-post-processing-in-call-of-duty-advanced-warfare/
	const static float2 SpiralSampleOffsets8[] = {
		{ -0.7071, 0.7071 },
		{ -0.0000, -0.8750 },
		{ 0.5303, 0.5303 },
		{ -0.6250, -0.0000 },
		{ 0.3536, -0.3536 },
		{ -0.0000, 0.3750 },
		{ -0.1768, -0.1768 },
		{ 0.1250, 0.0000 }
	};

	const static float2 PoissonSampleOffsets16[] = {
		{ -0.39721655431143005f, 0.8056832047758435f },
		{ 0.5039282018939948f, 0.8175656806923035f },
		{ -0.14008842764914875f, 0.5239821992425406f },
		{ -0.9385950332618932f, 0.3214309237575714f },
		{ 0.25282140190834174f, 0.37924512167905416f },
		{ 0.9223936032296853f, 0.332539962017578f },
		{ -0.5496451570034276f, 0.1790707762170039f },
		{ -0.37302426066908373f, -0.13877390665733164f },
		{ 0.03579198121130009f, -0.15676850000512513f },
		{ 0.4919267941196914f, -0.23310683759624068f },
		{ -0.8035590829710795f, -0.29468514494873416f },
		{ 0.8535425755478637f, -0.27933954067261685f },
		{ -0.34182152498958196f, -0.6383963127313933f },
		{ 0.0426828706429914f, -0.554272463115887f },
		{ 0.47470719643897386f, -0.7164602403811255f },
		{ 0.07000602455182418f, -0.9868660954557704f },
	};

	///////////////////////////////////////////////////////////
	// WHITE-LIKE HASHES
	///////////////////////////////////////////////////////////

	// https://www.shadertoy.com/view/XlGcRh
	// Helper Functions
	uint4 rotl(uint4 x, uint r)
	{
		return (x << r) | (x >> (32u - r));
	}

	uint rotr(uint x, uint r)
	{
		return (x >> r) | (x << (32u - r));
	}

	uint4 fmix(uint4 h)
	{
		h ^= h >> 16;
		h *= 2246822507u;  // 0x85ebca6b
		h ^= h >> 13;
		h *= 3266489917u;  // 0xc2b2ae35
		h ^= h >> 16;
		return h;
	}

	/** @brief Mixes one more word into each of four murmur3 hashes. */
	uint4 murmur3Mix(uint4 h, uint4 k)
	{
		k = rotl(k * 3432918353u, 15u) * 461845907u;  // 0xcc9e2d51, 0x1b873593
		return rotl(h ^ k, 13u) * 5u + 3864292196u;   // 0xe6546b64
	}

	uint murmur3(uint3 x, uint seed = 0)
	{
		return fmix(murmur3Mix(murmur3Mix(murmur3Mix(seed, x.x), x.y), x.z) ^ 12u).x;
	}

	/** @brief lowbias32 integer hash (Wellons, hash-prospector). */
	uint lowbias32(uint x)
	{
		x ^= x >> 16u;
		x *= 2146121005u;  // 0x7FEB352D
		x ^= x >> 15u;
		x *= 2221713035u;  // 0x846CA68B
		x ^= x >> 16u;
		return x;
	}

	uint pcg(inout uint state)
	{
		uint prevState = state;
		state = state * 747796405u + 2891336453u;
		uint word = ((prevState >> ((prevState >> 28u) + 4u)) ^ prevState) * 277803737u;
		return (word >> 22u) ^ word;
	}

	uint2 pcg2d(uint2 v)
	{
		v = v * 1664525u + 1013904223u;

		v.x += v.y * 1664525u;
		v.y += v.x * 1664525u;

		v = v ^ (v >> 16u);

		v.x += v.y * 1664525u;
		v.y += v.x * 1664525u;

		v = v ^ (v >> 16u);

		return v;
	}

	uint3 pcg3d(uint3 v)
	{
		v = v * 1664525u + 1013904223u;

		v.x += v.y * v.z;
		v.y += v.z * v.x;
		v.z += v.x * v.y;

		v ^= v >> 16u;

		v.x += v.y * v.z;
		v.y += v.z * v.x;
		v.z += v.x * v.y;

		return v;
	}

	uint iqint3(uint2 x)
	{
		uint2 q = 1103515245U * ((x >> 1U) ^ (x.yx));
		uint n = 1103515245U * ((q.x) ^ (q.y >> 3U));

		return n;
	}

	/** @brief Maps the low 23 random bits to [0, 1). */
	float BitsToFloat(uint bits)
	{
		return asfloat((bits & 0x007FFFFFu) | 0x3F800000u) - 1.0f;
	}

	float f1(inout uint state, out uint randBits)
	{
		randBits = pcg(state);
		return BitsToFloat(randBits);
	}

	float f1(inout uint state)
	{
		uint randBits;
		return f1(state, randBits);
	}

	float2 f2(inout uint state, out uint randBits)
	{
		randBits = pcg(state);
		uint bits0 = (randBits & 0x007FFFFFu) | 0x3F800000u;
		uint bits1 = (randBits >> 9) | 0x3F800000u;
		return float2(asfloat(bits0), asfloat(bits1)) - 1.0f;
	}

	float2 f2(inout uint state)
	{
		uint randBits;
		return f2(state, randBits);
	}

	float3 f3(inout uint state, out uint randBits)
	{
		randBits = pcg(state);
		uint bits0 = (randBits & 0x007FFFFFu) | 0x3F800000u;
		uint bits1 = ((randBits << 22 | randBits >> 10) & 0x007FFFFFu) | 0x3F800000u;
		uint bits2 = ((randBits << 11 | randBits >> 21) & 0x007FFFFFu) | 0x3F800000u;
		return float3(asfloat(bits0), asfloat(bits1), asfloat(bits2)) - 1.0f;
	}

	float3 f3(inout uint state)
	{
		uint randBits;
		return f3(state, randBits);
	}

	float4 f4(inout uint state, out uint randBits)
	{
		randBits = pcg(state);
		uint bits0 = (randBits & 0x007FFFFFu) | 0x3F800000u;
		uint bits1 = ((randBits << 24 | randBits >> 8) & 0x007FFFFFu) | 0x3F800000u;
		uint bits2 = ((randBits << 16 | randBits >> 16) & 0x007FFFFFu) | 0x3F800000u;
		uint bits3 = ((randBits << 8 | randBits >> 24) & 0x007FFFFFu) | 0x3F800000u;
		return float4(asfloat(bits0), asfloat(bits1), asfloat(bits2), asfloat(bits3)) - 1.0f;
	}

	float4 f4(inout uint state)
	{
		uint randBits;
		return f4(state, randBits);
	}

	///////////////////////////////////////////////////////////
	// BLUE-LIKE HASHES / LOW DISCREPANCY SEQUENCES
	///////////////////////////////////////////////////////////

	// Derived from the interleaved gradient function from Jimenez 2014 http://goo.gl/eomGso
	float InterleavedGradientNoise(float2 pxCoord)
	{
		float3 magic = float3(0.06711056f, 0.00583715f, 52.9829189f);
		return frac(magic.z * frac(dot(pxCoord, magic.xy)));
	}

	float InterleavedGradientNoise(float2 pxCoord, uint frame)
	{
		// Temporal factor
		float frameStep = float(frame % 16) * 0.0625f;
		pxCoord.x += frameStep * 4.7526;
		pxCoord.y += frameStep * 3.1914;

		return InterleavedGradientNoise(pxCoord);
	}

	// https://extremelearning.com.au/unreasonable-effectiveness-of-quasirandom-sequences/
	// https://www.shadertoy.com/view/mts3zN
	float R1Sequence(float idx, float seed = 0)
	{
		return frac(seed + idx * 0.61803398875);
	}

	float R1Modified(float idx, float seed = 0)
	{
		return frac(seed + idx * 0.38196601125);
	}

	float2 R2Sequence(float idx, float2 seed = 0)
	{
		return frac(seed + idx * float2(0.7548776662467, 0.569840290998));
	}

	float2 R2Modified(float idx, float2 seed = 0)
	{
		return frac(seed + idx * float2(0.245122333753, 0.430159709002));
	}

	/** @brief Whole-texel per-frame offset into a tiled noise texture, so temporal filters resolve its dither instead of keeping it as a static pattern. */
	float2 TemporalTileOffset(uint frame, float tileSize)
	{
		return floor(R2Sequence(frame) * tileSize);
	}

	float3 R3Sequence(float idx, float3 seed = 0)
	{
		return frac(seed + idx * float3(0.8191725133961, 0.6710436067038, 0.5497004779019));
	}

	float3 R3Modified(float idx, float3 seed = 0)
	{
		return frac(seed + idx * float3(0.180827486604, 0.328956393296, 0.450299522098));
	}

	///////////////////////////////////////////////////////////
	// NOISES
	///////////////////////////////////////////////////////////

	/** @brief Stable noise for an integer cell. */
	float CellNoise2D(int2 cell)
	{
		return float(iqint3(asuint(cell))) * (1.0f / 4294967296.0f);
	}

	/** @brief Lattice corners (00, 10, 01, 11) around a point and their cubic blend weights. */
	struct NoiseCell
	{
		int4 x;
		int4 y;
		float2 weight;
	};

	/** @brief Finds the corners around p. mask wraps the lattice: a power-of-two period minus one. */
	NoiseCell ValueNoiseCell(float2 p, int mask = -1)
	{
		const float2 base = floor(p);
		const float2 f = p - base;
		const int2 cell = int2(base);
		NoiseCell result;
		result.x = (cell.x + int4(0, 1, 0, 1)) & mask;
		result.y = (cell.y + int4(0, 0, 1, 1)) & mask;
		result.weight = f * f * (3.0 - 2.0 * f);
		return result;
	}

	/** @brief Blends one value per corner, in NoiseCell order. */
	float BlendNoiseCell(float4 values, float2 weight)
	{
		return lerp(lerp(values.x, values.y, weight.x), lerp(values.z, values.w, weight.x), weight.y);
	}

	/** @brief Interpolates cell noise with cubic smoothing weights. */
	float ValueNoise2D(float2 p, int mask = -1)
	{
		const NoiseCell c = ValueNoiseCell(p, mask);
		const float4 values = float4(CellNoise2D(int2(c.x.x, c.y.x)), CellNoise2D(int2(c.x.y, c.y.y)),
			CellNoise2D(int2(c.x.z, c.y.z)), CellNoise2D(int2(c.x.w, c.y.w)));
		return BlendNoiseCell(values, c.weight);
	}

	// Skip cells whose bounds cannot contain a closer feature.
	void UpdateNearestVoronoiCell2D(inout uint seed, inout float distanceSquared, inout float2 offset, int2 cell, float2 gridPos)
	{
		float2 cellMin = float2(cell);
		float2 cellOffset = clamp(gridPos, cellMin, cellMin + 1.0f) - gridPos;
		if (dot(cellOffset, cellOffset) >= distanceSquared)
			return;

		uint3 hash = pcg3d(uint3(asuint(cell), 0u));
		float2 candidateOffset = cellMin + float2(hash.xy) * (1.0f / 4294967296.0f) - gridPos;
		float candidateDistanceSquared = dot(candidateOffset, candidateOffset);
		if (candidateDistanceSquared < distanceSquared) {
			distanceSquared = candidateDistanceSquared;
			offset = candidateOffset;
			seed = hash.z;
		}
	}

	/** @brief Finds the nearest Voronoi feature in a 3x3 cell neighbourhood. */
	void FindNearestVoronoi2D(float2 gridPos, out uint seed, out float distance, out float2 offset)
	{
		// Floor keeps the Voronoi grid continuous across negative world coordinates.
		int2 gridCell = int2(floor(gridPos));
		seed = 0u;
		distance = 1.0e30f;
		offset = float2(0.0f, 0.0f);
		UpdateNearestVoronoiCell2D(seed, distance, offset, gridCell, gridPos);
		[unroll] for (int y = -1; y <= 1; y++)
		{
			[unroll] for (int x = -1; x <= 1; x++)
			{
				if (x != 0 || y != 0)
					UpdateNearestVoronoiCell2D(seed, distance, offset, gridCell + int2(x, y), gridPos);
			}
		}

		distance = sqrt(distance);
	}

	/**
	 * @brief Approximates Voronoi noise using only the containing cell's feature.
	 * Shares the exact search's hash, so it matches wherever that feature is nearest.
	 */
	void GetVoronoiCellFeature2D(float2 gridPos, out uint seed, out float distance, out float2 offset)
	{
		int2 gridCell = int2(floor(gridPos));
		uint3 hash = pcg3d(uint3(asuint(gridCell), 0u));
		offset = float2(gridCell) + float2(hash.xy) * (1.0f / 4294967296.0f) - gridPos;
		distance = length(offset);
		seed = hash.z;
	}

	// https://www.shadertoy.com/view/slB3z3
	/** @brief Dots the gradients of four corners with their offsets. */
	float4 perlinGradientDot(uint4 hash, float4 x, float4 y, float z)
	{
		// The last four bits of a hash pick two bits of each table: 0, 1 and 2 stand for a gradient of -1, 0 and 1.
		uint4 shift = (hash & 15u) * 2u;
		float4 gradientX = float4((0x52552222u >> shift) & 3u) - 1.0;
		float4 gradientY = float4((0x0A22550Au >> shift) & 3u) - 1.0;
		float4 gradientZ = float4((0x250A0A55u >> shift) & 3u) - 1.0;
		return gradientX * x + gradientY * y + gradientZ * z;
	}

	// range: -1 to 1
	float perlinNoise(float3 position, uint seed = 0x578437ADu)
	{
		float3 i_f = floor(position);
		float3 f = position - i_f;
		uint3 i = asuint(int3(i_f));
		// Corners 00, 10, 01, 11 of the lower and the upper layer
		float4 x = f.x - float4(0, 1, 0, 1);
		float4 y = f.y - float4(0, 0, 1, 1);
		uint4 column = murmur3Mix(murmur3Mix(seed, i.x + uint4(0, 1, 0, 1)), i.y + uint4(0, 0, 1, 1));
		float4 lower = perlinGradientDot(fmix(murmur3Mix(column, i.z) ^ 12u), x, y, f.z);
		float4 upper = perlinGradientDot(fmix(murmur3Mix(column, i.z + 1u) ^ 12u), x, y, f.z - 1.0);

		float3 u = f * f * (3.0 - 2.0 * f);  // wetness specific
		return lerp(
			lerp(lerp(lower.x, lower.y, u.x), lerp(lower.z, lower.w, f.x), u.y),
			lerp(lerp(upper.x, upper.y, u.x), lerp(upper.z, upper.w, f.x), u.y),
			u.z);
	}

}

#endif  // __RANDOM_DEPENDENCY_HLSL__
