#pragma once
#include <algorithm>
#include <cstdint>
#include <limits>
#include <numeric>
#include <span>
#include <vector>

namespace Util
{
	/**
     * @brief Converts elapsed timer ticks to milliseconds.
     * @param timeElapsed Number of timer ticks elapsed.
     * @param frequency Timer frequency (ticks per second).
     * @return Elapsed time in milliseconds.
     */
	inline float CalcFrameTime(uint64_t timeElapsed, uint64_t frequency)
	{
		return 1000.0f * static_cast<float>(timeElapsed) / static_cast<float>(frequency);
	}

	/**
     * @brief Calculates frames per second (FPS) from a frame time in milliseconds.
     * @param frameTimeMs Frame time in milliseconds.
     * @return Frames per second.
     */
	inline float CalcFPS(float frameTimeMs)
	{
		if (frameTimeMs <= 0.0f)
			return 0.0f;
		return 1000.0f / frameTimeMs;
	}

	/**
     * @brief Calculates the mean of a vector of floats.
     * @param v Vector of floats.
     * @return Mean value.
     */
	inline float Mean(const std::vector<float>& v)
	{
		if (v.empty())
			return 0.0f;
		return std::accumulate(v.begin(), v.end(), 0.0f) / static_cast<float>(v.size());
	}

	/**
     * @brief Calculates the median of a vector of floats.
     * @param v Vector of floats.
     * @return Median value. For even-sized vectors, returns the average of the two middle elements.
     */
	inline float Median(std::vector<float> v)
	{
		if (v.empty())
			return 0.0f;

		size_t n = v.size();
		size_t mid = n / 2;

		if (n % 2 == 1) {
			// Odd-sized vector: return the middle element
			std::nth_element(v.begin(), v.begin() + mid, v.end());
			return v[mid];
		} else {
			// Even-sized vector: return average of two middle elements
			std::nth_element(v.begin(), v.begin() + mid - 1, v.end());
			float lower = v[mid - 1];
			std::nth_element(v.begin() + mid, v.begin() + mid, v.end());
			float upper = v[mid];
			return (lower + upper) / 2.0f;
		}
	}

	/** @brief Cached QPC frequency in ticks per second; zero on failure. */
	inline int64_t GetQpcFrequency()
	{
		static const int64_t frequency = [] {
			LARGE_INTEGER value{};
			return QueryPerformanceFrequency(&value) && value.QuadPart > 0 ? value.QuadPart : int64_t{ 0 };
		}();
		return frequency;
	}

	/** @brief Monotonic QPC timestamp in ticks; zero on failure. */
	inline int64_t GetQpcTicks()
	{
		LARGE_INTEGER now{};
		return QueryPerformanceCounter(&now) ? now.QuadPart : 0;
	}

	/** @brief Convert a valid QPC interval to microseconds, without integer multiplication overflow. */
	constexpr double QpcElapsedUs(int64_t start, int64_t end, int64_t frequency)
	{
		return start > 0 && end >= start && frequency > 0 ?
		           static_cast<double>(end - start) * 1'000'000.0 / static_cast<double>(frequency) :
		           0.0;
	}

	/** @brief QPC deadline rounded up to the next tick; zero if timing is unavailable. */
	constexpr int64_t QpcDeadlineAfterMs(int64_t now, int64_t frequency, uint32_t delayMs)
	{
		if (now <= 0 || frequency <= 0)
			return 0;
		if (!delayMs)
			return now;
		const auto max = std::numeric_limits<int64_t>::max();
		const auto whole = frequency / 1000;
		const auto fraction = ((frequency % 1000) * delayMs + 999) / 1000;
		if (fraction > max - now || whole > (max - now - fraction) / delayMs)
			return max;
		return now + whole * delayMs + fraction;
	}

	/** @brief A missing counter or deadline must not permanently block retries. */
	constexpr bool QpcDeadlinePending(int64_t now, int64_t deadline)
	{
		return now > 0 && deadline > now;
	}

	/**
	 * @brief Linearly interpolated percentile of ascending-sorted samples; 0 when empty.
	 * @param a_sorted Samples in ascending order.
	 * @param a_fraction Percentile in [0, 1], clamped.
	 * @return Interpolated percentile value.
	 */
	template <class T>
	T Percentile(std::span<const T> a_sorted, double a_fraction)
	{
		if (a_sorted.empty())
			return T{};
		a_fraction = std::clamp(a_fraction, 0.0, 1.0);
		const auto position = a_fraction * static_cast<double>(a_sorted.size() - 1U);
		const auto lower = static_cast<std::size_t>(position);
		const auto upper = std::min(lower + 1U, a_sorted.size() - 1U);
		const auto fraction = position - static_cast<double>(lower);
		return static_cast<T>(a_sorted[lower] + (a_sorted[upper] - a_sorted[lower]) * fraction);
	}

	/**
	 * @brief High-resolution timer using QueryPerformanceCounter
	 * @return Current time in seconds as a double, or 0.0 if high-resolution timer is unavailable
	 */
	inline double GetNowSecs()
	{
		const auto frequency = GetQpcFrequency();
		if (!frequency)
			return 0.0;
		return static_cast<double>(GetQpcTicks()) / static_cast<double>(frequency);
	}
}
