#ifndef __SNOW_DEFORMATION_NOISE_HLSLI__
#define __SNOW_DEFORMATION_NOISE_HLSLI__

uint SDHashCell(int2 cell)
{
	uint2 q = uint2(cell) * uint2(1597334673u, 3812015801u);
	uint n = (q.x ^ q.y) * 1597334673u;
	n ^= n >> 15;
	return n * 2246822519u;
}

// mask wraps the lattice: pass a power-of-two period minus one.
float SDValueNoise(float2 position, int mask = -1)
{
	float2 base = floor(position);
	float2 f = position - base;
	f = f * f * (3.0 - 2.0 * f);
	int2 cell = int2(base);
	float a = SDHashCell(cell & mask) * (1.0 / 4294967296.0);
	float b = SDHashCell((cell + int2(1, 0)) & mask) * (1.0 / 4294967296.0);
	float c = SDHashCell((cell + int2(0, 1)) & mask) * (1.0 / 4294967296.0);
	float d = SDHashCell((cell + int2(1, 1)) & mask) * (1.0 / 4294967296.0);
	return lerp(lerp(a, b, f.x), lerp(c, d, f.x), f.y);
}

#endif
