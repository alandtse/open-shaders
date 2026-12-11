#ifndef __SNOW_DEFORMATION_SURFACE_HLSLI__
#define __SNOW_DEFORMATION_SURFACE_HLSLI__

// Shared blanket-grid dimensions; must match the existing CPU allocation.
#define BLANKET_TEXELS 128
#define BLANKET_CELL 64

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
