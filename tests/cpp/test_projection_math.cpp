#include "Utils/ProjectionMath.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <cmath>

namespace
{
	struct Frustum
	{
		float proj00;
		float proj11;
		float proj02;
		float proj12;
	};

	// Projects with the same convention as the shaders: ndc = p * view / depth, screen y down.
	void ProjectToScreen(const Frustum& frustum, float x, float y, float depth, float& u, float& v)
	{
		const float ndcX = frustum.proj00 * x / depth + frustum.proj02;
		const float ndcY = frustum.proj11 * y / depth + frustum.proj12;
		u = ndcX * 0.5f + 0.5f;
		v = 0.5f - ndcY * 0.5f;
	}
}

TEST_CASE("Screen-to-view reconstruction inverts an off-axis projection", "[projection][vr]")
{
	const Frustum frustums[] = {
		{ 0.6958f, 0.6885f, 0.1544f, 0.1973f },
		{ 0.6961f, 0.6921f, -0.1503f, 0.1777f },
		{ 1.2f, 0.9f, 0.0f, 0.0f },
	};

	for (const auto& frustum : frustums) {
		const auto transform = Util::ProjectionMath::MakeScreenToView(frustum.proj00, frustum.proj11, frustum.proj02, frustum.proj12, false);
		for (float depth : { 5.0f, 284.0f, 600.0f }) {
			for (float x : { -40.0f, 0.0f, 90.0f }) {
				for (float y : { -30.0f, 0.0f, 55.0f }) {
					float u = 0.0f;
					float v = 0.0f;
					ProjectToScreen(frustum, x, y, depth, u, v);
					REQUIRE((transform.mulX * u + transform.addX) * depth == Catch::Approx(x).margin(0.01f));
					REQUIRE((transform.mulY * v + transform.addY) * depth == Catch::Approx(y).margin(0.01f));
				}
			}
		}
	}
}

TEST_CASE("Ignoring off-axis offsets shifts the reconstructed position", "[projection][vr]")
{
	const Frustum frustum{ 0.6958f, 0.6885f, 0.1544f, 0.1973f };
	const auto diagonalOnly = Util::ProjectionMath::MakeScreenToView(frustum.proj00, frustum.proj11, 0.0f, 0.0f, false);

	float u = 0.0f;
	float v = 0.0f;
	ProjectToScreen(frustum, 0.0f, 0.0f, 100.0f, u, v);
	REQUIRE(std::abs((diagonalOnly.mulX * u + diagonalOnly.addX) * 100.0f) > 1.0f);
	REQUIRE(std::abs((diagonalOnly.mulY * v + diagonalOnly.addY) * 100.0f) > 1.0f);
}

TEST_CASE("Side-by-side scaling doubles only the x scale", "[projection][vr]")
{
	const auto single = Util::ProjectionMath::MakeScreenToView(0.7f, 0.69f, 0.15f, 0.2f, false);
	const auto sideBySide = Util::ProjectionMath::MakeScreenToView(0.7f, 0.69f, 0.15f, 0.2f, true);
	REQUIRE(sideBySide.mulX == Catch::Approx(single.mulX * 2.0f));
	REQUIRE(sideBySide.mulY == single.mulY);
	REQUIRE(sideBySide.addX == single.addX);
	REQUIRE(sideBySide.addY == single.addY);
}
