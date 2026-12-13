#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <random>
#include <vector>

#include "Features/ScreenSpacePhysicalParticles/NativeParticles/NativeParticleAtlas.h"
#include "Features/ScreenSpacePhysicalParticles/NativeParticles/NativeParticleCurves.h"
#include "Features/ScreenSpacePhysicalParticles/NativeParticles/NativeParticleLease.h"
#include "Features/ScreenSpacePhysicalParticles/NativeParticles/NativeParticleLifetime.h"

#include <catch2/catch_test_macros.hpp>

namespace Native = ScreenSpacePhysicalParticles::Native;

TEST_CASE("Native lifetime multiplier clamps and preserves visual rotation", "[sspp][native]")
{
	CHECK(Native::ClampLifetimeMultiplier(0) == .1F);
	CHECK(Native::ClampLifetimeMultiplier(100) == 10);
	CHECK(Native::ClampLifetimeMultiplier(std::numeric_limits<float>::quiet_NaN()) == 1);
	CHECK(Native::ClampLifetimeMultiplier(std::numeric_limits<float>::infinity()) == 1);
	Native::ColorCurve curve{ { { 1, 1, 1, 0 }, { 1, 1, 1, 1 }, { 1, 1, 1, 0 } }, .1F, .7F };
	for (float multiplier : { .1F, .5F, 1.0F, 2.0F, 10.0F }) {
		const auto timing = Native::ScaleLifetime(2, 10, .7F, -.3F, multiplier);
		CHECK(std::abs(timing.age / timing.lifespan - .2F) < 1e-6F);
		CHECK(std::abs(timing.angleAtBirth + timing.age * -.3F - .7F) < 1e-6F);
		for (float elapsed : { 0.0F, 1.0F, 6.0F, 7.0F, 8.0F }) {
			const auto color = Native::EvaluateColor(curve, (timing.age + elapsed * multiplier) / timing.lifespan);
			CHECK(std::abs(color.a - Native::EvaluateColor(curve, (2 + elapsed) / 10).a) < 1e-5F);
		}
		Native::Lease lease;
		lease.Pin();
		lease.Submit(100, timing.lifespan - timing.age);
		CHECK_FALSE(lease.Reusable(100 + 8 * multiplier));
		CHECK(lease.Reusable(100 + 8 * multiplier + .3));
	}
}

TEST_CASE("Native delayed admission preserves normalized age and remaining life", "[sspp][native]")
{
	const auto transferred = Native::ScaleLifetime(.1F, 2, .6F, 3, 2);
	CHECK(std::abs(transferred.angleAtBirth + 3 * transferred.age - .6F) < 1e-6F);
	constexpr float age = 1.5F, lifespan = 2, angle = .6F, spin = -3;
	for (float multiplier : { .1F, 1.0F, 2.0F, 10.0F }) {
		const auto lifetime = Native::ScaleLifetime(age, lifespan, angle, spin, multiplier);
		CHECK(std::abs(lifetime.age / lifetime.lifespan - age / lifespan) < 1e-6F);
		CHECK(std::abs(lifetime.angleAtBirth + spin * lifetime.age - angle) < 1e-5F);
		CHECK(std::abs((lifetime.lifespan - lifetime.age) - (lifespan - age) * multiplier) < 1e-5F);
	}
}

TEST_CASE("Native scale curves resample within bounds and keep endpoints", "[sspp][native]")
{
	std::array<float, Native::kScaleSamples> table{};
	for (const unsigned size : { 1U, 2U, 127U, 128U, 129U, 160U, 256U, 1024U }) {
		std::vector<float> source(size);
		for (unsigned i = 0; i < size; ++i)
			source[i] = std::lerp(3.5F, .1F, float(i) / std::max(size - 1, 1U));
		float maximum = 1;
		const auto count = Native::CopyScaleCurve(source, table, maximum);
		REQUIRE(count == std::min(size, Native::kScaleSamples));
		CHECK(table[0] == source.front());
		CHECK(table[count - 1] == source.back());
		CHECK(maximum == 3.5F);
		for (unsigned i = 0; i < count; ++i) {
			const float expected = std::lerp(3.5F, .1F, float(i) / std::max(count - 1, 1U));
			CHECK(std::abs(table[i] - expected) < 1e-6F);
			if (size <= Native::kScaleSamples)
				CHECK(table[i] == source[i]);
		}
		for (unsigned i = count; i < table.size(); ++i)
			CHECK(table[i] == 0);
	}
	std::array<float, 160> spike{};
	spike[80] = 7;
	float maximum = 1;
	CHECK(Native::CopyScaleCurve(spike, table, maximum) == 128);
	CHECK(maximum == 7);
	CHECK(Native::CopyScaleCurve({}, table, maximum) == 0);
	for (const float invalid : { -1.0F, std::numeric_limits<float>::infinity(), std::numeric_limits<float>::quiet_NaN() }) {
		spike[80] = invalid;
		CHECK(Native::CopyScaleCurve(spike, table, maximum) == 0);
	}
}

TEST_CASE("Native scale curves match reference interpolation for random curves", "[sspp][native]")
{
	std::array<float, Native::kScaleSamples> table{};
	std::mt19937 random(47219);
	for (unsigned curve = 0; curve < 1024; ++curve) {
		const unsigned count = 129 + random() % 4096;
		std::vector<float> source(count);
		for (float& value : source)
			value = std::ldexp(float(random() % 4096) / 4096, int(random() % 60) - 30);
		float maximum = 1;
		REQUIRE(Native::CopyScaleCurve(source, table, maximum) == Native::kScaleSamples);
		CHECK(table.front() == source.front());
		CHECK(table.back() == source.back());
		for (unsigned i = 0; i < table.size(); ++i) {
			const double location = double(i) * double(count - 1) / double(table.size() - 1);
			const auto a = static_cast<unsigned>(location), b = std::min(a + 1, count - 1);
			const float reference = std::lerp(source[a], source[b], float(location - a));
			const float tolerance = std::max({ 1e-20F, source[a], source[b] }) * 2e-6F;
			CHECK(std::isfinite(table[i]));
			CHECK(table[i] >= 0);
			CHECK(table[i] <= maximum);
			CHECK(std::abs(table[i] - reference) <= tolerance);
		}
	}
}

TEST_CASE("Native leases protect queued and live imports", "[sspp][native]")
{
	Native::Lease material, physics;
	material.Pin();
	physics.Pin();
	CHECK_FALSE(material.Reusable(100));
	material.Submit(1, 2);
	physics.Submit(1, 2);
	CHECK_FALSE(material.Reusable(3.25));
	CHECK_FALSE(physics.Reusable(3.25));
	material.Pin();
	CHECK_FALSE(material.Reusable(100));
	material.Submit(3, 4);
	CHECK(physics.Reusable(3.26));
	CHECK_FALSE(material.Reusable(3.26));
	for (unsigned i = 0; i < 10000; ++i)
		CHECK_FALSE(material.Reusable(3.26));
	CHECK(material.Reusable(7.26));
	for (unsigned i = 0; i < 10000; ++i) {
		const double time = 8 + i;
		material.Pin();
		material.Pin();
		material.Submit(time, .1F);
		CHECK_FALSE(material.Reusable(time + 2));
		material.Submit(time, .5F);
		CHECK(material.Reusable(time + 1));
		CHECK(material.pins == 0);
	}
}

TEST_CASE("Native PackRGB round-trips opaque white", "[sspp][native]")
{
	CHECK(unsigned(float(Native::PackRGB({ 1, 1, 1, 1 }))) == 0xFFFFFFU);
}

TEST_CASE("Native atlas transforms rectangles and rejects non-finite input", "[sspp][native]")
{
	std::array<float, 4> rect{ .25F, .5F, .125F, .25F };
	CHECK(Native::TransformAtlasRect(rect, { .5F, 0, 2, 4 }));
	CHECK(rect == std::array<float, 4>{ 1, 1, .5F, 1 });
	CHECK_FALSE(Native::TransformAtlasRect(rect, { std::numeric_limits<float>::quiet_NaN(), 0, 1, 1 }));
}

TEST_CASE("Native atlas frames play once and then loop", "[sspp][native]")
{
	const Native::AtlasAnimation animation{ 1, 7, 4, 0 };
	std::uint32_t atlasAlpha = 2, atlasState = 0;
	REQUIRE(Native::SnapshotAtlasAnimation(animation, 20U << 16, 0, atlasAlpha, atlasState));
	CHECK((atlasAlpha & 65535U) == 2U);
	CHECK(Native::EvaluateAtlasFrame(animation, atlasAlpha, atlasState, 0) == 2U);
	CHECK(Native::EvaluateAtlasFrame(animation, atlasAlpha, atlasState, .25F) == 7U);
	CHECK(Native::EvaluateAtlasFrame(animation, atlasAlpha, atlasState, .3F) == 4U);
	CHECK(Native::EvaluateAtlasFrame({}, atlasAlpha, atlasState, 1) == 2U);
	CHECK_FALSE(Native::SnapshotAtlasAnimation(animation, 65535U, 0, atlasAlpha, atlasState));
}

TEST_CASE("Native atlas descriptors outside the atlas are rejected", "[sspp][native]")
{
	std::array<std::byte, 0x30 + 7 * sizeof(float)> modifier{};
	const auto read = [&](std::array<float, 7> fields) {
		std::memcpy(modifier.data() + 0x30, fields.data(), sizeof(fields));
		Native::AtlasAnimation result;
		return Native::ReadAtlasAnimation(modifier.data(), 16, result);
	};
	CHECK(read({ 0, 0, 15, 0, 0, 30, 0 }));
	CHECK_FALSE(read({ 0, 0, 16, 0, 0, 30, 0 }));
	CHECK_FALSE(read({ 8, 0, 4, 0, 0, 30, 0 }));
	CHECK_FALSE(read({ 0, 0, 15, 0, 0, -1, 0 }));
}
