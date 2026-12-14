#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <utility>
#include <vector>

#include "Features/ScreenSpacePhysicalParticles/PhysicalBlood/WeaponTrailCurve.h"

#include <catch2/catch_test_macros.hpp>

namespace
{
	struct Point
	{
		float x{}, y{}, z{};
		Point operator+(Point p) const { return { x + p.x, y + p.y, z + p.z }; }
		Point operator-(Point p) const { return { x - p.x, y - p.y, z - p.z }; }
		Point operator*(float a) const { return { x * a, y * a, z * a }; }
	};
	using History = BloodTrail::History<Point>;

	History::Sample Pose(double t)
	{
		return { { float(100 * t), float(100 * t * t), 0 }, { float(100 * t), float(100 * t * t), 32 }, t };
	}
}

TEST_CASE("Weapon trail history interpolates unequal-time segments and emits in order", "[sspp][blood]")
{
	History history;
	std::vector<double> starts;
	const auto emit = [&](size_t i) {
		starts.push_back(history.samples[i].time);
		const auto c = history.Segment(i, true);
		for (float u : { 0.f, .2f, .7f, 1.f }) {
			const double dt = history.samples[i + 1].time - history.samples[i].time, t = history.samples[i].time + u * dt;
			auto p = c.Position(u), v = c.Derivative(u) * (1 / float(dt));
			CHECK(std::abs(p.x - 100 * t) < .0001);
			CHECK(std::abs(p.y - 100 * t * t) < .0001);
			CHECK(std::abs(v.x - 100) < .002);
			CHECK(std::abs(v.y - 200 * t) < .002);
		}
	};
	for (double t : { 0., .01, .04 }) {
		history.Push(Pose(t));
		history.Drain(false, emit);
	}
	CHECK(starts.empty());
	history.Push(Pose(.06));
	history.Drain(false, emit);
	CHECK(starts == std::vector<double>{ 0, .01 });
	history.Push(Pose(.10));
	history.Drain(false, emit);
	CHECK(starts == std::vector<double>{ 0, .01, .04 });
	history.Drain(true, emit);
	history.Drain(true, emit);
	CHECK(starts == std::vector<double>{ 0, .01, .04, .06 });
}

TEST_CASE("Weapon trail short swings flush every segment exactly once", "[sspp][blood]")
{
	History history;
	std::vector<double> starts;
	for (unsigned count : { 2, 3 }) {
		history = {};
		starts.clear();
		for (unsigned i = 0; i < count; ++i)
			history.Push(Pose(i * .01));
		history.Drain(false, [&](size_t) { FAIL_CHECK("Short swing emitted early"); });
		history.Drain(true, [&](size_t i) { starts.push_back(history.samples[i].time); });
		CHECK(starts.size() == count - 1);
	}
}

TEST_CASE("Weapon trail resets on a non-monotonic timestamp", "[sspp][blood]")
{
	History history;
	for (double t : { 0., .01, .04 })
		history.Push(Pose(t));
	history.Drain(true, [](size_t) {});
	history.Push(Pose(-1));
	CHECK(history.count == 1);
	CHECK(history.next == 0);
}

TEST_CASE("Weapon trail clip windows admit only the hit span", "[sspp][blood]")
{
	History history;
	std::vector<std::array<float, 2>> windows;
	for (double t : { 0., .01, .04, .06 }) {
		history.Push(Pose(t));
		history.Drain(false, [&](size_t i) {
			auto w = BloodTrail::Clip(history.samples[i].time, history.samples[i + 1].time, .025, .05);
			if (w[1] > w[0])
				windows.push_back(w);
		});
	}
	CHECK(windows.size() == 1);
	CHECK(std::abs(windows[0][0] - .5f) < 1e-6f);
	CHECK(windows[0][1] == 1);
	history.Drain(true, [&](size_t i) {
		auto w = BloodTrail::Clip(history.samples[i].time, history.samples[i + 1].time, .025, .05);
		CHECK(w[0] == 0);
		CHECK(std::abs(w[1] - .5f) < 1e-6f);
	});
}

TEST_CASE("Weapon trail arc density is frame-rate independent", "[sspp][blood]")
{
	History history;
	unsigned baseline{};
	for (unsigned hz : { 30, 60, 144 }) {
		history = {};
		float phase = 0;
		unsigned total = 0;
		const auto countSegment = [&](size_t i) {
			auto c = history.Segment(i, true);
			float length = 0;
			auto old = c.Position(0);
			for (unsigned j = 1; j <= 32; ++j) {
				auto p = c.Position(j / 32.f);
				auto d = p - old;
				length += std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z);
				old = p;
			}
			float amount = phase + length * 2;
			total += unsigned(amount);
			phase = amount - std::floor(amount);
		};
		for (unsigned frame = 0; frame <= hz; ++frame) {
			history.Push(Pose(double(frame) / hz));
			history.Drain(false, countSegment);
		}
		history.Drain(true, countSegment);
		if (!baseline)
			baseline = total;
		CHECK(total == baseline);
	}
}
