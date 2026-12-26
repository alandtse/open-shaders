#ifndef SSPP_ACTOR_SURFACE_RECORD_INCLUDED
#define SSPP_ACTOR_SURFACE_RECORD_INCLUDED
struct ActorSurfaceRecord
{
	uint4 Identity;
	float4 Water;
	float4 WorldUVSize;
};  // generation, actor, occupied, actor slot; water height; world units per UV, faded snow amount
#endif
