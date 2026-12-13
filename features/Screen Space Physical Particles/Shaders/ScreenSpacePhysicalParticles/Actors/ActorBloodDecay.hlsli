#ifndef SSPP_ACTOR_BLOOD_DECAY_INCLUDED
#define SSPP_ACTOR_BLOOD_DECAY_INCLUDED
static const float ActorBloodDryFloor = .25;
float ActorBloodDecay(float stored, float scale)
{
	return min(stored, ActorBloodDryFloor) + max(stored - ActorBloodDryFloor, 0) * scale;
}
#endif
