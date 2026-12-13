#ifndef SSPP_PARTICLE_MARKERS_INCLUDED
#define SSPP_PARTICLE_MARKERS_INCLUDED

// Marker values render passes read out of particle state, kept apart from the simulation cbuffers so a
// vertex or pixel shader can include them without declaring the compute frame constants.
static const float SSPP_CONTACT_ATTACHED = -4.0;

// Directions this close to vertical fall back to the world Y reference axis.
static const float SSPP_VERTICAL_REFERENCE = 0.999f;

#endif
