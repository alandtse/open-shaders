#ifndef __SNOW_DEFORMATION_SURFACE_HLSLI__
#define __SNOW_DEFORMATION_SURFACE_HLSLI__

// Shared blanket-grid dimensions; must match the existing CPU allocation.
#define SD_TILE_TEXELS 64
#define SD_FIELD_TEXELS 2048
#define BLANKET_TEXELS 128
#define BLANKET_CELL 64

// Wrap in world units before dividing, or the address rounds differently as the origin scrolls.
float2 SDWrappedGridCell(float2 position, float2 originCell, float cellSize, int gridSize)
{
	const float period = cellSize * gridSize;
	precise float2 phase = position + originCell * cellSize;
	precise float2 wrapped = phase - floor(phase / period) * period;
	precise float2 cell = wrapped / cellSize;
	return cell;
}

float2 SDGridUV(float2 cell, float inverseSize)
{
	return (cell + 0.5) * inverseSize;
}

// R is additional snow, G is original landscape. Both are signed world-unit offsets.
static const float SDRimSupportDepth = 4.0;
static const float SDSnowBuryDepth = 0.75;

// Separable cubic fades preserve the square field's inner and outer bounds,
// while avoiding the derivative crease where max(abs(x), abs(y)) switches axes.
// Shared by draw and support-probe shaders; does not change the outer blanket fade.
float SDFieldFade(float2 position, float centre, float start, float inverseWidth)
{
	const float2 t = 1.0 - saturate((abs(position - centre) - start) * inverseWidth);
	const float2 weight = t * t * (3.0 - 2.0 * t);
	return weight.x * weight.y;
}

float SDBlanketFade(float2 position, float4 fade)
{
	const float2 delta = abs(position - fade.xy);
	return saturate(max(delta.x, delta.y) * fade.z + fade.w);
}

float SDRemainingSnow(float raise, float snowField)
{
	if (raise <= 0.0)
		return 0.0;
	const float supported = snowField > 0.0 ? snowField * saturate(raise / SDRimSupportDepth) : snowField;
	return max(raise + supported, 0.0);
}

// With no raised blanket, the R channel represents legacy procedural snow
// relief. Its stored amplitude is coverage-weighted; only mask its dry edge.
float SDFlatSnowHeight(float field, float procedural)
{
	return field * saturate(procedural * 255.0);
}

float SDSurfaceHeight(float raise, float2 field, float fade = 1.0, float flatSnow = 0.0)
{
	return field.y + (SDRemainingSnow(raise, field.x) + SDFlatSnowHeight(field.x, flatSnow)) * fade;
}

// Signed override (-1 reveals the base, +1 buries it). potential is the uncarved footprint, so holes reveal the base.
float SDBurialBlend(float potential, float remaining, float fade)
{
	if (potential <= 0.0)
		return 0.0;
	const float influence = saturate(potential / SDSnowBuryDepth);
	return (2.0 * saturate(remaining / min(potential, SDSnowBuryDepth)) - 1.0) * fade * influence;
}

// Deferred burial saturation: reuse existing TEXCOORD12.zw.
static const float SDBurialInterpolantTag = 2.0;

float2 SDBurialInterpolants(float potential, float remaining, float fade)
{
	if (potential <= 0.0)
		return float2(0.0, SDBurialInterpolantTag);
	const float depth = min(potential, SDSnowBuryDepth);
	const float weight = saturate(potential / SDSnowBuryDepth) * fade;
	const float ratio = min(remaining, 2.0 * depth) / depth;
	return float2(weight * ratio, SDBurialInterpolantTag + weight);
}

bool SDHasBurialInterpolants(float taggedWeight)
{
	return taggedWeight > 1.0;
}

float SDDecodeBurialInterpolants(float2 data)
{
	if (!SDHasBurialInterpolants(data.y))
		return clamp(data.y, -1.0, 1.0);
	const float weight = saturate(data.y - SDBurialInterpolantTag);
	return 2.0 * clamp(data.x, 0.0, weight) - weight;
}

#endif
