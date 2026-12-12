#include <array>
#include <cmath>

#include "Features/ScreenSpacePhysicalParticles/Fields/AmbientGusts.h"

#include <catch2/catch_test_macros.hpp>

namespace
{
	using ScreenSpacePhysicalParticles::AmbientGusts;

	float Integrate(float dt, float duration)
	{
		AmbientGusts field;
		AmbientGusts::Settings settings;
		settings.frequency = 0.1F;
		settings.duration = duration;
		float sum = 0;
		float previousX = 0;
		bool started = false, finished = false;
		for (float time = 0; time < 25; time += dt) {
			auto samples = field.Update(dt, { time * 10000, 0, 0 }, { 2100, 2100, 700 }, { 140, 0, 0 }, settings);
			CHECK(samples.size() <= 1);
			if (samples.empty()) {
				finished = started;
				continue;
			}
			CHECK_FALSE(finished);
			const auto& sample = samples[0];
			CHECK(std::isfinite(std::hypot(sample.acceleration[0], sample.acceleration[1], sample.acceleration[2])));
			if (started)
				CHECK(sample.position[0] - previousX < 140 * dt + 0.02F);
			previousX = sample.position[0];
			started = true;
			sum += std::hypot(sample.acceleration[0], sample.acceleration[1], sample.acceleration[2]) * dt;
		}
		CHECK(started);
		CHECK(finished);
		return sum;
	}

	float Peak(float dt, float duration, float halfLife)
	{
		AmbientGusts field;
		AmbientGusts::Settings settings;
		settings.frequency = 0.1F;
		settings.duration = duration;
		settings.strength = 3;
		float velocity = 0, peak = 0;
		for (float time = 0; time < 25; time += dt) {
			const auto samples = field.Update(dt, {}, { 2100, 2100, 700 }, { 140, 0, 0 }, settings, halfLife);
			velocity *= std::exp2(-dt / halfLife);
			if (!samples.empty())
				velocity += std::hypot(samples[0].acceleration[0], samples[0].acceleration[1], samples[0].acceleration[2]) * dt;
			peak = std::max(peak, velocity);
		}
		return peak;
	}
}

TEST_CASE("AmbientGusts boost is invariant to timestep and duration", "[sspp][gusts]")
{
	const float reference = Integrate(1.0F / 30, 6);
	for (float dt : { 1.0F / 15, 1.0F / 60, 1.0F / 120 })
		for (float duration : { 1.0F, 6.0F, 15.0F })
			CHECK(std::abs(Integrate(dt, duration) - reference) < 0.05F);
}

TEST_CASE("AmbientGusts cancels when paused, calm, disabled or reset", "[sspp][gusts]")
{
	AmbientGusts field;
	AmbientGusts::Settings settings;
	const std::array bounds{ 2100.0F, 2100.0F, 700.0F };
	CHECK(field.Update(0, {}, bounds, { 140, 0, 0 }, settings).empty());
	CHECK(field.Update(0.1F, {}, bounds, {}, settings).empty());
	CHECK_FALSE(field.Update(0.1F, {}, bounds, { 0, -140, 0 }, settings).empty());
	settings.frequency = 0;
	CHECK(field.Update(0.1F, {}, bounds, { 140, 0, 0 }, settings).empty());
	settings.frequency = 6;
	field.Reset();
	settings.frequency = 0;
	CHECK(field.Update(0.1F, {}, bounds, { 140, 0, 0 }, settings).empty());
}

TEST_CASE("AmbientGusts emits every direction within its cascade bounds", "[sspp][gusts]")
{
	AmbientGusts field;
	AmbientGusts::Settings settings;
	const std::array bounds{ 2100.0F, 2100.0F, 700.0F };
	settings.frequency = 6;
	settings.duration = 15;
	unsigned maximum = 0;
	unsigned kindsSeen = 0;
	for (unsigned frame = 0; frame < 30 * 600; ++frame) {
		auto samples = field.Update(1.0F / 30, {}, bounds, { 0, -1400, 0 }, settings);
		maximum = std::max(maximum, unsigned(samples.size()));
		for (const auto& sample : samples) {
			kindsSeen |= 1U << unsigned(sample.kind);
			for (unsigned axis = 0; axis < 3; ++axis)
				CHECK(std::abs(sample.position[axis]) <= bounds[axis] + 0.01F);
			const auto& a = sample.acceleration;
			switch (sample.kind) {
			case AmbientGusts::Kind::Along:
				CHECK(a[0] == 0);
				CHECK(a[1] <= 0);
				CHECK(a[2] == 0);
				break;
			case AmbientGusts::Kind::Cross:
				CHECK(a[1] == 0);
				CHECK(a[2] == 0);
				break;
			case AmbientGusts::Kind::Opposing:
				CHECK(a[0] == 0);
				CHECK(a[1] >= 0);
				CHECK(a[2] == 0);
				break;
			case AmbientGusts::Kind::Updraft:
				CHECK(a[0] == 0);
				CHECK(a[1] == 0);
				CHECK(a[2] >= 0);
				break;
			default:
				FAIL("Invalid kind");
			}
		}
	}
	CHECK(kindsSeen == 15);
	CHECK(maximum >= 2);
	CHECK(maximum <= AmbientGusts::kCapacity);
}

TEST_CASE("AmbientGusts selection reaches nearby air for every kind", "[sspp][gusts]")
{
	AmbientGusts nearby;
	AmbientGusts::Settings settings;
	settings.frequency = 6;
	settings.duration = 6;
	settings.radius = 1050;
	unsigned fairKinds = 0;
	std::array<float, 4> closest{ 100, 100, 100, 100 };
	for (unsigned frame = 0; frame < 30 * 42; ++frame) {
		for (const auto& s : nearby.Update(1.0F / 30, {}, { 3945, 3945, 1972.5F }, { 1000, 0, 0 }, settings)) {
			const unsigned kind = unsigned(s.kind);
			fairKinds |= 1U << kind;
			const float d = std::sqrt(s.position[0] * s.position[0] + s.position[1] * s.position[1] + s.position[2] * s.position[2]) / s.radius;
			closest[kind] = std::min(closest[kind], d);
		}
	}
	CHECK(fairKinds == 15);
	for (float d : closest)
		CHECK(d < 0.55F);
}

TEST_CASE("AmbientGusts damping compensation preserves the peak boost", "[sspp][gusts]")
{
	const float reference = Integrate(1.0F / 30, 6);
	for (float dt : { 1.0F / 15, 1.0F / 30, 1.0F / 120 }) {
		for (float duration : { 6.0F, 15.0F }) {
			const float peak = Peak(dt, duration, 0.83F);
			CHECK(peak >= 3 * reference * 0.95F);
			CHECK(peak <= 3 * reference * 1.07F);
		}
	}
}
