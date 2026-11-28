#ifndef __SNOW_DEFORMATION_SURFACE_HLSLI__
#define __SNOW_DEFORMATION_SURFACE_HLSLI__

// Based on Bottle-Compendium's packed R32_FLOAT field. Four low mantissa bits
// hold the surface ID. IDs are always loaded discretely, never interpolated.
static const uint SD_SURFACE_MASK = 15u;
static const uint SD_SNOW = 0u;
static const int SD_FIELD_MASK = 2047;

uint SDDecodeKind(float value)
{
	return min(asuint(value) & SD_SURFACE_MASK, 7u);
}

float SDDecodeHeight(float value)
{
	return asfloat(asuint(value) & ~SD_SURFACE_MASK);
}

float SDPackSurface(float height, uint kind)
{
	const uint bits = asuint(height) & ~SD_SURFACE_MASK;
	return (bits & 0x7f800000u) == 0u ? 0.0 : asfloat(bits | (kind & SD_SURFACE_MASK));
}

// Hardware linear filtering of packed floats is safe for displacement magnitude:
// the tag perturbs it by <=15 ULPs. Never decode a filtered value as a surface ID.
float SDDominantPackedValue(Texture2D<float> field, float2 texel)
{
	const float nearest = field.Load(int3((int2)floor(texel) & SD_FIELD_MASK, 0));
	if (nearest != 0.0)
		return nearest;
	const float2 p = texel - 0.5;
	const int2 i = int2(floor(p));
	const float2 f = frac(p);
	const float4 values = float4(field.Load(int3(i & SD_FIELD_MASK, 0)),
		field.Load(int3((i + int2(1, 0)) & SD_FIELD_MASK, 0)),
		field.Load(int3((i + int2(0, 1)) & SD_FIELD_MASK, 0)),
		field.Load(int3((i + int2(1, 1)) & SD_FIELD_MASK, 0)));
	const float4 weights = abs(values) * float4((1.0 - f.x) * (1.0 - f.y), f.x * (1.0 - f.y), (1.0 - f.x) * f.y, f.x * f.y);
	const float a = max(weights.x, weights.y);
	const float b = max(weights.z, weights.w);
	return a >= b ? (weights.x >= weights.y ? values.x : values.y) : (weights.z >= weights.w ? values.z : values.w);
}

float SDSnowOnlyAt(Texture2D<float> field, int2 texel)
{
	const float v = field.Load(int3(texel & SD_FIELD_MASK, 0));
	return SDDecodeKind(v) == SD_SNOW ? SDDecodeHeight(v) : 0.0;
}

float SDSnowOnlyLinear(Texture2D<float> field, float2 texel)
{
	const float2 p = texel - 0.5;
	const int2 i = int2(floor(p));
	const float2 f = frac(p);
	return lerp(lerp(SDSnowOnlyAt(field, i), SDSnowOnlyAt(field, i + int2(1, 0)), f.x),
		lerp(SDSnowOnlyAt(field, i + int2(0, 1)), SDSnowOnlyAt(field, i + int2(1, 1)), f.x), f.y);
}

#endif
