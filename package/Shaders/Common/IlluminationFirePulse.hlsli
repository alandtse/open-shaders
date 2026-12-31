#ifndef ILLUMINATION_FIRE_PULSE_HLSLI
#define ILLUMINATION_FIRE_PULSE_HLSLI

#ifdef __cplusplus
#	include <cmath>
#endif

namespace FirePulse
{
#ifdef __cplusplus
	using std::sin;
#endif

	/** @brief Keep the phase continuous for a carried flame and independent of camera or light ordering. */
	inline float Phase(float3 base)
	{
		const float3 frequency = float3(0.0131f, 0.0197f, 0.0268f);
		return base.x * frequency.x + base.y * frequency.y + base.z * frequency.z;
	}

	/** @brief Linear emission multiplier shared by the plume, direct lights and secondary hits. */
	inline float Gain(float seconds, float phase, bool candle)
	{
		const float3 rates = float3(15.7f, 27.1f, 49.3f);
		const float3 amplitudes = float3(0.14f, 0.085f, 0.055f);
		const float modulationRate = 6.7f;
		const float modulationDepth = 1.24f;
		const float candleResponse = 0.44f;
		const float drift = modulationDepth * sin(modulationRate * seconds + phase);
		const float flicker = amplitudes.x * sin(rates.x * seconds + phase + drift) +
		                      amplitudes.y * sin(rates.y * seconds - phase) +
		                      amplitudes.z * sin(rates.z * seconds + phase - drift);
		return 1.0f + (candle ? candleResponse : 1.0f) * flicker;
	}
}
#endif
