// Two activity counters per blanket node, following the shared particle ribbons.
static const uint STCounterWords = 2u * 256u * 256u;
bool STTagged(uint payload) { return payload == 0x53540302u || (payload - 0x53540304u) < 2u; }
// Two monotonic activity counters per blanket node. The solver snapshots differences,
// so resetting a field or reusing a wrapped cell cannot replay old particle events.
void STActivity(float2 xy, uint channel)
{
	uint n, stride;
	Counters.GetDimensions(n, stride);
	if (SSPPFeatureCounterPad.y && SSPPFeatureCounterPad.y + STCounterWords == n && all(isfinite(xy))) {
		uint2 slot = uint2(int2(floor(xy / 32 + .5)) & 255);
		InterlockedAdd(Counters[SSPPFeatureCounterPad.y + 2u * (slot.x + 256u * slot.y) + channel], 1u);
	}
}
