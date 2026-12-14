#include <cmath>
#include <numbers>

#include "Features/ScreenSpacePhysicalParticles/Core/ViewSector.h"
#include "Features/ScreenSpacePhysicalParticles/PhysicalSnow/SnowfallRate.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

using Catch::Approx;
using ScreenSpacePhysicalParticles::SnowfallRate;
using ScreenSpacePhysicalParticles::Core::ViewSectorVolumeFraction;

TEST_CASE("View sector fraction matches the uniform-density sector share", "[sspp][snow]")
{
	constexpr float pi = std::numbers::pi_v<float>;
	for (float halfAngle : { 0.0F, 0.25F, 0.5F * pi, pi })
		for (float inner : { 0.0F, 0.25F, 0.6F })
			for (float background : { 0.0F, 0.25F, 1.0F }) {
				const float share = halfAngle / pi;
				const float outer = 1.0F - inner * inner;
				const float expected = inner * inner + outer * (share + (1.0F - share) * background);
				CHECK(ViewSectorVolumeFraction(halfAngle, inner, background) == Approx(expected));
			}
}

TEST_CASE("View sector fraction clamps every argument", "[sspp][snow]")
{
	constexpr float pi = std::numbers::pi_v<float>;
	CHECK(ViewSectorVolumeFraction(-1.0F, 0.0F, 0.0F) == Approx(0.0F));
	CHECK(ViewSectorVolumeFraction(2.0F * pi, 0.0F, 0.0F) == Approx(1.0F));
	CHECK(ViewSectorVolumeFraction(pi, -1.0F, 0.0F) == Approx(1.0F));
	CHECK(ViewSectorVolumeFraction(pi, 2.0F, 0.0F) == Approx(1.0F));
	CHECK(ViewSectorVolumeFraction(0.0F, 0.0F, 2.0F) == Approx(1.0F));
	CHECK(ViewSectorVolumeFraction(0.0F, 0.0F, -1.0F) == Approx(0.0F));
}

TEST_CASE("Snowfall rate fills a cylinder at the requested density", "[sspp][snow]")
{
	constexpr float pi = std::numbers::pi_v<float>;
	const float cylinder = 2.0F * pi * 10.0F * 10.0F * 8.0F;
	CHECK(SnowfallRate(2.0F, 10.0F, 8.0F, pi, 0.0F, 1.0F) == Approx(cylinder));
	CHECK(SnowfallRate(2.0F, 10.0F, 8.0F, 0.0F, 0.0F, 0.0F) == Approx(0.0F));
	CHECK(SnowfallRate(2.0F, 10.0F, 8.0F, 0.5F * pi, 0.0F, 0.0F) == Approx(0.5F * cylinder));
	CHECK(SnowfallRate(0.0F, 10.0F, 8.0F, pi, 0.0F, 1.0F) == Approx(0.0F));
	const float doubled = SnowfallRate(2.0F, 20.0F, 8.0F, pi, 0.0F, 1.0F);
	CHECK(doubled == Approx(4.0F * cylinder));
}
