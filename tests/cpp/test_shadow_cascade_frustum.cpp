#include "EngineFixes/ShadowmapCascadeFrustum.h"

#include <catch2/catch_test_macros.hpp>

namespace
{
	struct Frustum
	{
		float fLeft, fRight, fTop, fBottom, fNear, fFar;
		bool bOrtho;
	};

	void CheckSymmetrized(const Frustum& original, float horizontal, float vertical)
	{
		const auto widened = ShadowmapCascadeFrustum::Symmetrize(original);
		CHECK(widened.fRight == horizontal);
		CHECK(widened.fLeft == -horizontal);
		CHECK(widened.fTop == vertical);
		CHECK(widened.fBottom == -vertical);
		CHECK(widened.fNear == original.fNear);
		CHECK(widened.fFar == original.fFar);
		CHECK(widened.bOrtho == original.bOrtho);
	}
}

TEST_CASE("Sun cascade fit frustum covers both opposing edges", "[shadow-cascade-frustum]")
{
	SECTION("Larger left and bottom edges")
	{
		CheckSymmetrized({ -1.4f, 1.2f, 0.9f, -1.3f, 5.0f, 1000.0f, false }, 1.4f, 1.3f);
	}
	SECTION("Larger right and top edges")
	{
		CheckSymmetrized({ -1.2f, 1.4f, 1.3f, -0.9f, 5.0f, 1000.0f, true }, 1.4f, 1.3f);
	}
	SECTION("Symmetric frustum is unchanged")
	{
		CheckSymmetrized({ -1.0f, 1.0f, 0.75f, -0.75f, 5.0f, 1000.0f, false }, 1.0f, 0.75f);
	}
}
