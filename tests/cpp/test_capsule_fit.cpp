#include <cmath>

#include "Utils/CapsuleFit.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

using Catch::Approx;

TEST_CASE("Box capsule fit follows the longest side", "[sspp][collision]")
{
	const float half[]{ 2.0f, 1.0f, 4.0f };
	const auto mean = Util::FitBoxCapsule(half, Util::BoxCapsuleRadius::kMeanOfOtherHalves);
	CHECK(mean.axis == 2);
	CHECK(mean.radius == Approx(1.5f));
	CHECK(mean.reach == Approx(2.5f));

	const auto hypotenuse = Util::FitBoxCapsule(half, Util::BoxCapsuleRadius::kHypotenuseOfOtherHalves);
	CHECK(hypotenuse.axis == 2);
	CHECK(hypotenuse.radius == Approx(std::hypot(2.0f, 1.0f)));
	CHECK(hypotenuse.reach == Approx(4.0f));
}

TEST_CASE("Box capsule fit ties resolve to the first longest side", "[sspp][collision]")
{
	const float half[]{ 3.0f, 3.0f, 3.0f };
	const auto mean = Util::FitBoxCapsule(half, Util::BoxCapsuleRadius::kMeanOfOtherHalves);
	CHECK(mean.axis == 0);
	CHECK(mean.radius == Approx(3.0f));
	CHECK(mean.reach == Approx(0.0f));

	const auto hypotenuse = Util::FitBoxCapsule(half, Util::BoxCapsuleRadius::kHypotenuseOfOtherHalves);
	CHECK(hypotenuse.axis == 0);
	CHECK(hypotenuse.radius == Approx(std::hypot(3.0f, 3.0f)));
	CHECK(hypotenuse.reach == Approx(3.0f));
}

TEST_CASE("Box capsule fit prefers the earlier side on a two-way tie", "[sspp][collision]")
{
	const float half[]{ 1.0f, 5.0f, 5.0f };
	const auto fit = Util::FitBoxCapsule(half, Util::BoxCapsuleRadius::kMeanOfOtherHalves);
	CHECK(fit.axis == 1);
	CHECK(fit.radius == Approx(3.0f));
	CHECK(fit.reach == Approx(2.0f));
}
