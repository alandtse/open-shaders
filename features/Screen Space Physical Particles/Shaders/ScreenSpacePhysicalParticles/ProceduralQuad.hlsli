#ifndef SCREEN_SPACE_PHYSICAL_PARTICLES_PROCEDURAL_QUAD_INCLUDED
#define SCREEN_SPACE_PHYSICAL_PARTICLES_PROCEDURAL_QUAD_INCLUDED

float2 GetProceduralQuadCorner(uint vertex)
{
	if (vertex == 0u)
		return float2(-1.0f, -1.0f);
	if (vertex == 1u)
		return float2(-1.0f, 1.0f);
	if (vertex == 2u)
		return float2(1.0f, -1.0f);
	return float2(1.0f, 1.0f);
}

#endif
