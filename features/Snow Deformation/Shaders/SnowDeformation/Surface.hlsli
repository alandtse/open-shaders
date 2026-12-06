#ifndef __SNOW_DEFORMATION_SURFACE_HLSLI__
#define __SNOW_DEFORMATION_SURFACE_HLSLI__

// R is additional snow, G is original landscape. Both are signed world-unit offsets.
float SDSurfaceHeight(float raise, float2 field)
{
	return field.y + (raise > 0.0 ? max(raise + field.x, 0.0) : 0.0);
}

float SDRemainingSnow(float raise, float blanket)
{
	return raise > 0.0 ? max(raise + blanket, 0.0) : 0.0;
}

#endif
