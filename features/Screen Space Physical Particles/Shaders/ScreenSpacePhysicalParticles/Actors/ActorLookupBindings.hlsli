#ifndef SSPP_ACTOR_LOOKUP_BINDINGS_INCLUDED
#define SSPP_ACTOR_LOOKUP_BINDINGS_INCLUDED
StructuredBuffer<uint> ActorLookupBindings : register(t18);
StructuredBuffer<uint> ActorMeshBindings : register(t19);
uint ActorLookupSlot(uint actor, uint capsule)
{
	uint slot = ActorLookupBindings[actor * SSPP_ACTOR_CAPSULES + capsule];
	return slot < SSPP_ACTOR_COLLISION_ACTORS * SSPP_ACTOR_CAPSULES ? slot : 0xffffffff;
}
uint ActorPaintSlot(uint actor, uint mesh)
{
	return ActorMeshBindings[actor * SSPP_COATING_SURFACES + mesh];
}
#endif
