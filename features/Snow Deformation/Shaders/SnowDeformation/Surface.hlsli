#ifndef __SNOW_DEFORMATION_SURFACE_HLSLI__
#define __SNOW_DEFORMATION_SURFACE_HLSLI__

// Shared blanket-grid dimensions; must match the existing CPU allocation.
#define SD_TILE_TEXELS 64
#define SD_FIELD_TEXELS 2048
#define BLANKET_TEXELS 128
#define BLANKET_CELL 64

// Form the physical phase before converting to texels. The fine/coarse
// cell sizes (0.75 and 3 world units) are exact, but their reciprocals
// are not. Scaling a local position before adding the ring origin can
// round differently when that origin scrolls. Use one bounded world
// position for both the texel address and procedural blanket noise.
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
	// Keep the half-texel offset after wrapping. The wrap sampler still
	// supplies the bilinear neighbours across the last/first texel seam.
	return (cell + 0.5) * inverseSize;
}

// R is additional snow, G is original landscape. Both are signed world-unit offsets.
static const float SDRimSupportDepth = 4.0;
// The physical blanket now contains the irregularities; keep the material
// transition narrow so a visible hole is close to the actual terrain.
static const float SDSnowBuryDepth = 0.75;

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

// Potential is the original, uncarved footprint. A procedural hole inside
// it must reveal the base even though its initial physical height is zero.
// Fade the override continuously into native Snow Cover at the outermost
// thin edge. At or above the existing burial depth, keep the original rule.
float SDBurialBlend(float potential, float remaining, float fade)
{
	if (potential <= 0.0)
		return 0.0;
	const float influence = saturate(potential / SDSnowBuryDepth);
	return (2.0 * saturate(remaining / min(potential, SDSnowBuryDepth)) - 1.0) * fade * influence;
}

#endif
