#ifndef SSPP_RADIAL_CUBE_FACES_INCLUDED
#define SSPP_RADIAL_CUBE_FACES_INCLUDED

static const float3 RadialForward[6] = {
	float3(1, 0, 0), float3(-1, 0, 0), float3(0, 1, 0),
	float3(0, -1, 0), float3(0, 0, 1), float3(0, 0, -1)
};
static const float3 RadialRight[6] = {
	float3(0, 0, -1), float3(0, 0, 1), float3(1, 0, 0),
	float3(1, 0, 0), float3(1, 0, 0), float3(-1, 0, 0)
};
static const float3 RadialUp[6] = {
	float3(0, 1, 0), float3(0, 1, 0), float3(0, 0, -1),
	float3(0, 0, 1), float3(0, 1, 0), float3(0, 1, 0)
};

#endif
