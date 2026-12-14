#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>

#include "Features/ScreenSpacePhysicalParticles/OrthographicHeightUpdate.h"

#include <catch2/catch_test_macros.hpp>

using ScreenSpacePhysicalParticles::OrthographicHeightUpdate;

TEST_CASE("Height update marks the whole map when refresh is not reused", "[sspp][height]")
{
	for (unsigned n : { 128U, 1024U, 2048U, 4096U }) {
		const auto reset = OrthographicHeightUpdate::Build(n, { 0, 0 }, false);
		CHECK_FALSE(reset.preserve);
		CHECK(reset.regionCount == 1);
		CHECK(reset.DirtyCount() == n * n);
	}
}

TEST_CASE("Height update dirty regions match the exposed destination texels", "[sspp][height]")
{
	for (unsigned n : { 7u, 13u, 32u, 65u }) {
		for (int dx : { -int(n), 1 - int(n), -8, -1, 0, 1, 8, int(n) - 1, int(n) }) {
			for (int dy : { -int(n), 1 - int(n), -8, -1, 0, 1, 8, int(n) - 1, int(n) }) {
				const auto update = OrthographicHeightUpdate::Build(n, { dx, dy }, true);
				if (std::abs(dx) >= int(n) || std::abs(dy) >= int(n)) {
					CHECK_FALSE(update.preserve);
					CHECK(update.regionCount == 1);
					CHECK(update.DirtyCount() == n * n);
					continue;
				}
				unsigned dirty = 0;
				for (unsigned y = 0; y < n; ++y)
					for (unsigned x = 0; x < n; ++x) {
						unsigned coverage = 0;
						for (unsigned r = 0; r < update.regionCount; ++r)
							coverage += int(x) >= update.rectangles[r][0] && int(x) < update.rectangles[r][2] &&
							            int(y) >= update.rectangles[r][1] && int(y) < update.rectangles[r][3];
						const bool exposed = int(x) + dx < 0 || int(x) + dx >= int(n) || int(y) + dy < 0 || int(y) + dy >= int(n);
						CHECK(coverage == unsigned(exposed));
						dirty += exposed;
					}
				CHECK(update.DirtyCount() == dirty);
			}
		}
	}
}
