#include "ScreenSpacePhysicalParticles/Actors/ActorCapsuleCoordinates.hlsli"
#include "ScreenSpacePhysicalParticles/Actors/ActorLookupBindings.hlsli"

Texture2DArray<uint> ActorPaintLookup : register(t16);

bool SSPPActorCanPaint(SSPPCollisionCandidate hit, float3 position)
{
	uint actor = 0;
	[loop] for (; actor < ActorCount; ++actor) if (SSPPLoadActor(actor).Identity == hit.ActorIdentity) break;
	if (actor == ActorCount || hit.Surface.y == 0)
		return false;
	uint cap = hit.Surface.y - 1;
	uint slot = ActorLookupSlot(actor, cap);
	if (slot == 0xffffffff)
		return false;
	SSPPActorCapsule capsule = SSPPLoadCapsule(actor, cap);
	float3 local = mul(Basis(capsule), position - (capsule.PointA + capsule.PointB) * .5);
	uint entry = ActorPaintLookup.Load(int4(CapsulePixel(local, capsule), slot, 0));
	return entry != 0 && ActorPaintSlot(actor, PaintMesh(entry)) < SSPP_COATING_SURFACES;
}
