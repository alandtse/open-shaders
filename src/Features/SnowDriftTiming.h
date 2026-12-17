#pragma once
// Called once per frame. Faster rates request more complete solver ticks
// instead of multiplying just the wind term. Keep one tick of catch-up
// after a slow frame, dropping any extended stall. Reset on pause/freeze.
inline float advanceBankClock(float now, float rate, float& last)
{
	if (last < 0) {
		last = now;
		return 0;
	}
	const float interval = .25f / (rate > 1 ? rate : 1);
	if (now - last < interval)
		return -1;
	last += interval;
	if (now - last > interval)
		last = now - interval;
	return interval * rate;
}
