#ifndef SNOW_TRANSPORT_LAYOUT
#define SNOW_TRANSPORT_LAYOUT

static const float STInvalidHeight = -100000.0;
static const float STHeightFloor = -90000.0;
static const float STMaxDepth = 64.0;
static const float STFullCoverage = .999;
static const int STGridWidth = 256;
static const float STCellSize = 32.0;
static const float STWindSampleHeight = 32.0;
static const float STMinDrop = 32.0;
static const uint STGround = 0x53540302u;
static const uint STRoof = 0x53540304u;
static const uint STLip = 0x53540305u;
static const float STSoftGrainStart = .95;
static const uint STPayloadKindMask = 7u, STFirstElevatedPayloadKind = STRoof & STPayloadKindMask, STLipPayload = STLip & STPayloadKindMask;
static const uint STLandClearanceMask = 0x1efu;
static const int STLandClearanceRowStride = 3;
static const uint eastLink = 1u, westLink = 2u, northLink = 4u, southLink = 8u;
static const uint northEastLink = 16u, southWestLink = 32u, northWestLink = 64u, southEastLink = 128u;
static const uint STCardinalLinkMask = eastLink | westLink | northLink | southLink;
static const float STWaterGroundTolerance = .5, STGroundMinNormalZ = .72;
static const float STPowderScalarLimit = -.5, STSkyDriftScalarLimit = -1.5, STOpaquePowderScalarLimit = -2.5, STSkyDriftScalar = -2.0;

uint SnowSlot(int2 cell)
{
	return (cell.x & (STGridWidth - 1)) + STGridWidth * (cell.y & (STGridWidth - 1));
}
#endif
