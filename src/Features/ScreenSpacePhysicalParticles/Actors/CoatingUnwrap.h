#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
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
	/// Vertex data of one draw. Dynamic shapes such as heads keep positions outside the vertex buffer: positionBytes is 0 and dynamicPositions has one entry per vertex.
	struct VertexSource
	{
		std::span<const std::byte> buffer;
		std::uint32_t offset{}, stride{}, positionBytes{}, uvOffset{};
		std::span<const std::array<float, 3>> dynamicPositions;
	};
	struct Vertex
	{
		std::array<float, 3> position{};
		std::uint32_t materialUV{};
	};
	/// Reads one vertex; empty when any part of it lies outside the source.
	std::optional<Vertex> ReadVertex(const VertexSource& source, std::int64_t index);
	using Result = std::vector<std::vector<Triangle>>;
	Result Generate(const std::vector<Mesh>& meshes, std::array<float, 2>* unitsPerUV = nullptr);
}
