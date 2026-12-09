#ifndef REFLECTION_SOURCE_HLSLI
#define REFLECTION_SOURCE_HLSLI

// Source history is R32G32_FLOAT. Non-terrain sources keep their original (kind, distance).
// Terrain uses the integer part of x for kind 3 and its fractional part for signed world X;
// y is signed world Y. Both coordinates are rounded to one game unit. All 21 bits of X
// fit exactly in a float in [3,4), and signed Y is exactly representable too.
// Out-of-range coordinates keep kind 3 but mark the history invalid; never wrap or clamp.
static const float kTerrainCoordOffset = 1048576.0;
static const float kTerrainCoordRange = 2097152.0;

uint ReflectionSourceKind(float2 source)
{
	return (uint)floor(source.x);
}

float2 EncodeTerrainSource(float2 worldXY)
{
	const float2 q = round(worldXY);
	if (!all(abs(q) <= kTerrainCoordOffset) || any(q >= kTerrainCoordOffset))
		return float2(3.0, kTerrainCoordOffset);
	return float2(3.0 + (q.x + kTerrainCoordOffset) / kTerrainCoordRange, q.y);
}

float2 TerrainSourceCoordinates(float2 source)
{
	return float2(round(frac(source.x) * kTerrainCoordRange) - kTerrainCoordOffset, source.y);
}

bool TerrainSourceCoordinatesValid(float2 source, float2 worldXY)
{
	return ReflectionSourceKind(source) == 3u && all(worldXY >= -kTerrainCoordOffset) && all(worldXY < kTerrainCoordOffset);
}

bool DecodeTerrainSource(float2 source, out float2 worldXY)
{
	worldXY = TerrainSourceCoordinates(source);
	return TerrainSourceCoordinatesValid(source, worldXY);
}

#endif
