#pragma once
// Limit hitch recovery to one tick so a stall cannot trigger a burst of transfers.
inline float advanceBankClock(float now, float rate, float& last)
{
	if (last < 0) {
		last = now;
		return 0;
	}
	constexpr float tickSeconds = .25f;
	const float interval = tickSeconds / (rate > 1 ? rate : 1);
	if (now - last < interval)
		return -1;
	last += interval;
	if (now - last > interval)
		last = now - interval;
	return interval * rate;
}
