#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

#include "Features/ScreenSpacePhysicalParticles/Fields/PressureFilter.h"

#include <catch2/catch_test_macros.hpp>

using ScreenSpacePhysicalParticles::PressureFilter;

TEST_CASE("Pressure filter coefficients match the finite Jacobi inverse", "[sspp][pressure]")
{
	double worst = 0;
	for (unsigned iterations = 1; iterations <= 100; ++iterations) {
		const auto filter = PressureFilter::Build(iterations);
		for (unsigned sample = 0; sample <= 1024; ++sample) {
			const double t = 2.0 * sample / 1024 - 1;
			double reference = 0, power = 1;
			for (unsigned j = 0; j < iterations; ++j) {
				reference += (2.0 / 3.0) * power;
				power *= (1 + 2 * t) / 3;
			}
			double current = 0, previous = 0;
			for (unsigned k = filter.degree; k > 0; --k) {
				const double next = 2 * t * current - previous + filter.coefficients[k];
				previous = current;
				current = next;
			}
			worst = std::max(worst, std::abs(t * current - previous + filter.coefficients[0] - reference));
		}
	}
	CHECK(worst < 5e-6);
}
