// Six sets of 16 counters plus two sets of 8 wind counters appended after ribbon storage by the matching DLL.
static const uint STTraceWords = 6u * 16u + 2u * 8u;
static const uint STCounterWords = STTraceWords + 2u * 256u * 256u;
bool STTagged(uint payload) { return (payload - 0x53540302u) < 4u; }
void STCount(uint payload, uint stage)
{
	if (STTagged(payload) && SSPPFeatureCounterPad.y != 0u) {
		uint n, stride;
		Counters.GetDimensions(n, stride);
		if (SSPPFeatureCounterPad.y + STCounterWords == n)
			InterlockedAdd(Counters[SSPPFeatureCounterPad.y + (payload & 7u) * 16u + stage], 1u);
	}
}

// Evaluated source attempts before the weather and drop tests, split by layer.
void STWindCount(bool elevated, uint zone)
{
	if (SSPPFeatureCounterPad.y != 0u && zone < 8u) {
		uint n, stride;
		Counters.GetDimensions(n, stride);
		if (SSPPFeatureCounterPad.y + STCounterWords == n)
			InterlockedAdd(Counters[SSPPFeatureCounterPad.y + 96u + (elevated ? 8u : 0u) + zone], 1u);
	}
}

// Two monotonic activity counters per blanket node. The solver snapshots differences,
// so resetting a field or reusing a wrapped cell cannot replay old particle events.
void STActivity(float2 xy, uint channel)
{
	uint n, stride;
	Counters.GetDimensions(n, stride);
	if (SSPPFeatureCounterPad.y && SSPPFeatureCounterPad.y + STCounterWords == n && all(isfinite(xy))) {
		uint2 slot = uint2(int2(floor(xy / 32 + .5)) & 255);
		InterlockedAdd(Counters[SSPPFeatureCounterPad.y + STTraceWords + 2u * (slot.x + 256u * slot.y) + channel], 1u);
	}
}
