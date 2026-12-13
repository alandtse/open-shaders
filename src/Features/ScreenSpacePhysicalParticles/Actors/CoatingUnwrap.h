#pragma once
#include <array>
#include <cstdint>
#include <vector>

namespace ScreenSpacePhysicalParticles::CoatingUnwrap
{
	struct Mesh
	{
		std::vector<std::array<float, 3>> positions;
		std::vector<std::uint32_t> indices;
	};
	struct Triangle
	{
		std::array<float, 4> u{}, v{};
	};
	using Result = std::vector<std::vector<Triangle>>;
	Result Generate(const std::vector<Mesh>& meshes, std::array<float, 2>* unitsPerUV = nullptr);
}
