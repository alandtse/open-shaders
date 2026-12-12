#pragma once

#include <algorithm>
#include <array>
#include <cstdint>

namespace ScreenSpacePhysicalParticles
{
	/** @brief Polynomial coefficients of the finite-difference pressure solve, evaluated as a Chebyshev series. */
	struct alignas(16) PressureFilter
	{
		std::uint32_t iterations{}, degree{};
		std::uint32_t padding[2]{};
		std::array<float, 100> coefficients{};

		static constexpr double kNegligibleTail = 1.0e-6;

		/** @brief Builds the coefficients for a_iterations Jacobi iterations, clamped to the supported range. */
		static PressureFilter Build(std::uint32_t a_iterations)
		{
			PressureFilter result;
			result.iterations = std::clamp(a_iterations, 1U, 100U);
			std::array<double, 100> power{}, sum{};
			power[0] = 1;
			for (std::uint32_t j = 0; j < result.iterations; ++j) {
				std::array<double, 100> next{};
				for (std::uint32_t k = 0; k < result.iterations; ++k) {
					sum[k] += (2.0 / 3.0) * power[k];
					next[k] += power[k] / 3.0;
					if (k > 0)
						next[k - 1] += power[k] / 3.0;
					if (k + 1 < result.iterations)
						next[k + 1] += (k == 0 ? 2.0 : 1.0) * power[k] / 3.0;
				}
				power = next;
			}
			result.degree = result.iterations - 1;
			double tail = 0;
			while (result.degree > 0 && tail + sum[result.degree] < kNegligibleTail)
				tail += sum[result.degree--];
			for (std::uint32_t k = 0; k <= result.degree; ++k)
				result.coefficients[k] = static_cast<float>(sum[k]);
			return result;
		}
	};
	static_assert(sizeof(PressureFilter) == 416);
}
