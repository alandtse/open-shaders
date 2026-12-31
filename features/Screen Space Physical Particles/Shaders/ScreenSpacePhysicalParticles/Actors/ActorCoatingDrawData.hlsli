#ifndef SSPP_ACTOR_COATING_DRAW_DATA_INCLUDED
#define SSPP_ACTOR_COATING_DRAW_DATA_INCLUDED

#include "Common/Permutation.hlsli"

// Layout matches ActorCoatings::MaterialParameters, written by ActorCoatings::WriteDrawData.
#define CoatingSlot asuint(Permutation::PerDrawFeatureData[2].x)
#define CoatingBlood asuint(Permutation::PerDrawFeatureData[2].y)
#define CoatingSnow asuint(Permutation::PerDrawFeatureData[2].z)
#define CoatingEnabled asuint(Permutation::PerDrawFeatureData[2].w)
#define CoatingSnowRoughness Permutation::PerDrawFeatureData[3].x
#define CoatingBloodScale Permutation::PerDrawFeatureData[3].y
#define CoatingSnowScale Permutation::PerDrawFeatureData[3].z
#define CoatingSnowBrightness Permutation::PerDrawFeatureData[3].w
#define CoatingGrainScale Permutation::PerDrawFeatureData[4].xy
#define CoatingMeltwaterExponent Permutation::PerDrawFeatureData[4].z
#define CoordinatesEnabled asuint(Permutation::PerDrawFeatureData[5].x)
#define FirstCoatingVertex asuint(Permutation::PerDrawFeatureData[5].y)

#endif
