#ifndef __SNOW_DEFORMATION_SURFACE_HLSLI__
#define __SNOW_DEFORMATION_SURFACE_HLSLI__

// R is additional snow, G is original landscape. Both are signed world-unit offsets.
static const float SDRimSupportDepth = 4.0;
static const float SDSnowBuryDepth = 2.0;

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

// Signed material override: zero keeps ordinary Snow Cover, -1 reveals the base,
// +1 fully buries it. Use unfaded thickness so player movement does not change it.
float SDBurialBlend(float raise, float remaining, float fade)
{
	return raise > 0.0 ? (2.0 * saturate(remaining / SDSnowBuryDepth) - 1.0) * fade : 0.0;
}

#endif
