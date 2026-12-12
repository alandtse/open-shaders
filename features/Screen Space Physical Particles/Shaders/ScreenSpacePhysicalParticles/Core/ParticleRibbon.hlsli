#ifndef SSPP_PARTICLE_RIBBON_INCLUDED
#define SSPP_PARTICLE_RIBBON_INCLUDED

// Fixed tail of the ordinary SoA buffers; must match ParticleRuntime::kRibbonCount/kRibbonParticles.
static const uint SSPP_RIBBON_COUNT = 256u;
static const uint SSPP_RIBBON_PARTICLES = 32u;
static const uint SSPP_RIBBON_SUBDIVISIONS = 4u;
cbuffer SSPPRibbonConstants : register(b7)
{
	uint RibbonParticleBase;
	uint RibbonMetadataBase;
	uint RibbonQueueBase;
	uint RibbonQueueCount;
};
// Metadata: alive mask, permanently broken outgoing links, generation, splat scale (float bits).
uint RibbonMeta(uint ribbon) { return RibbonMetadataBase + ribbon * 4u; }

uint RibbonBrokenLinks(uint alive, uint previousBreaks, uint separated)
{
	return previousBreaks | separated | ~(alive & (alive >> 1u)) | 0x80000000u;
}
#endif
