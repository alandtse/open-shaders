#include "Common/SnowTransportLayout.hlsli"

static const uint STChannels = 2u;
static const uint STCounterWords = STChannels * STGridWidth * STGridWidth;
static const uint STElevatedPayloadCount = 2u;
bool STTagged(uint payload) { return payload == STGround || (payload - STRoof) < STElevatedPayloadCount; }

// Cumulative counts let the solver reject stale events when grid cells wrap.
void STActivity(float2 xy, uint channel)
{
	uint n, stride;
	Counters.GetDimensions(n, stride);
	if (SSPPFeatureCounterPad.y && SSPPFeatureCounterPad.y + STCounterWords == n && all(isfinite(xy))) {
		uint slot = SnowSlot(int2(floor(xy / STCellSize + .5)));
		InterlockedAdd(Counters[SSPPFeatureCounterPad.y + STChannels * slot + channel], 1u);
	}
}
