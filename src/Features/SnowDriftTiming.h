#pragma once
inline constexpr float kNoBankTick = -1.0f;
// Limit hitch recovery to one tick so a stall cannot trigger a burst of transfers.
inline float advanceBankClock(float now, float rate, float& last)
{
	if (last < 0) {
		last = now;
		return 0;
	}
	constexpr float tickSeconds = .25f, minimumRate = 1.f;
	const float interval = tickSeconds / (rate > minimumRate ? rate : minimumRate);
	if (now - last < interval)
		return kNoBankTick;
	last += interval;
	if (now - last > interval)
		last = now - interval;
	return interval * rate;
}
