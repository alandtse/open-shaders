#pragma once
#include <algorithm>
#include <array>
#include <cstddef>

namespace BloodTrail
{
	inline std::array<float, 2> Clip(double start, double end, double hit, double expires)
	{
		return { static_cast<float>(std::clamp((hit - start) / (end - start), 0.0, 1.0)),
			static_cast<float>(std::clamp((expires - start) / (end - start), 0.0, 1.0)) };
	}
	template <class Point>
	struct Curve
	{
		Point p0{}, p1{}, m0{}, m1{};  // tangents scaled to the segment's duration
		Point Position(float u) const
		{
			const float u2 = u * u, u3 = u2 * u;
			return p0 * (2 * u3 - 3 * u2 + 1) + m0 * (u3 - 2 * u2 + u) +
			       p1 * (-2 * u3 + 3 * u2) + m1 * (u3 - u2);
		}
		Point Derivative(float u) const
		{
			return p0 * (6 * u * u - 6 * u) + m0 * (3 * u * u - 4 * u + 1) +
			       p1 * (-6 * u * u + 6 * u) + m1 * (3 * u * u - 2 * u);
		}
	};
	template <class Point>
	struct History
	{
		struct Sample
		{
			Point base{}, tip{};
			double time{};
		};
		std::array<Sample, 4> samples{};
		std::size_t count{}, next{};
		void Push(Sample sample)
		{
			if (count && sample.time <= samples[count - 1].time) {
				count = next = 0;
			}
			if (count == 4) {
				std::move(samples.begin() + 1, samples.end(), samples.begin());
				--count;
				if (next)
					--next;
			}
			samples[count++] = sample;
		}
		Curve<Point> Segment(std::size_t i, bool tip) const
		{
			const auto point = [&](std::size_t j) { return tip ? samples[j].tip : samples[j].base; };
			const auto slope = [&](std::size_t j) { return (point(j + 1) - point(j)) *
				                                           static_cast<float>(1 / (samples[j + 1].time - samples[j].time)); };
			const auto tangent = [&](std::size_t j) {
				if (count == 2)
					return slope(0);
				if (j == 0)
					return slope(0) - (slope(1) - slope(0)) *
					                      static_cast<float>((samples[1].time - samples[0].time) / (samples[2].time - samples[0].time));
				if (j == count - 1)
					return slope(j - 1) + (slope(j - 1) - slope(j - 2)) *
					                          static_cast<float>((samples[j].time - samples[j - 1].time) / (samples[j].time - samples[j - 2].time));
				const double before = samples[j].time - samples[j - 1].time, after = samples[j + 1].time - samples[j].time;
				return slope(j - 1) * static_cast<float>(after / (before + after)) + slope(j) * static_cast<float>(before / (before + after));
			};
			const float dt = static_cast<float>(samples[i + 1].time - samples[i].time);
			return { point(i), point(i + 1), tangent(i) * dt, tangent(i + 1) * dt };
		}
		template <class Emit>
		void Drain(bool flush, Emit emit)
		{
			if (count < 2 || (!flush && count < 4))
				return;
			const auto end = flush ? count - 1 : count - 2;
			while (next < end) {
				emit(next);
				++next;
			}
		}
	};
}
