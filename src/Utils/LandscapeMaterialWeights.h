#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>

// Native LAND weight extraction shared by landscape consumers. No engine types
// are required here, so the reconstruction can be tested without Skyrim.
namespace LandscapeMaterialWeights
{
	inline constexpr std::size_t GridSize = 17;
	inline constexpr std::size_t GridVertices = GridSize * GridSize;
	inline constexpr std::size_t EngineLayers = 6;
	inline constexpr std::size_t MaterialCount = 8;
	inline constexpr std::uint8_t Rigid = 7;

	using NativeGrid = std::array<std::array<std::uint8_t, GridVertices>, EngineLayers>;
	using MaterialWeights = std::array<float, MaterialCount>;

	// Match the existing Landscape Seams Fix interpretation of LAND exactly.
	// The caller resolves the default texture and owns the LAND data lifetime.
	template <class LoadedData, class Texture>
	void ReadNativeQuad(const LoadedData& a_data, std::uint32_t a_quad,
		Texture* a_defaultTexture, std::array<Texture*, EngineLayers>& a_slots, NativeGrid& a_grid)
	{
		auto* base = a_data.defQuadTextures[a_quad];
		a_slots[0] = base != nullptr ? base : a_defaultTexture;
		for (std::size_t layer = 0; layer + 1 < EngineLayers; ++layer)
			a_slots[layer + 1] = a_data.quadTextures[a_quad][layer];

		for (std::size_t vertex = 0; vertex < GridVertices; ++vertex) {
			int total = 0;
			for (std::size_t layer = 0; layer < EngineLayers; ++layer)
				total += static_cast<std::uint8_t>(a_data.percents[a_quad][vertex][layer]);
			a_grid[0][vertex] = static_cast<std::uint8_t>(std::clamp(255 - total, 0, 255));
			for (std::size_t layer = 0; layer + 1 < EngineLayers; ++layer)
				a_grid[layer + 1][vertex] = a_slots[layer + 1] != nullptr ? static_cast<std::uint8_t>(a_data.percents[a_quad][vertex][layer]) : std::uint8_t{ 0 };
		}
	}

	// Map native or healed layer weights to the eight physical material classes.
	// Classify absent or unrecognized layers as rigid before calling this helper.
	// Do not discard disabled materials: they must keep their share of the mix.
	template <std::size_t Layers>
	MaterialWeights Aggregate(const std::array<std::uint8_t, Layers>& a_weights,
		const std::array<std::uint8_t, Layers>& a_kinds)
	{
		MaterialWeights result{};
		unsigned total = 0;
		for (std::size_t layer = 0; layer < Layers; ++layer) {
			const auto kind = a_kinds[layer] < MaterialCount ? a_kinds[layer] : Rigid;
			result[kind] += static_cast<float>(a_weights[layer]);
			total += a_weights[layer];
		}
		if (total == 0) {
			result[Rigid] = 1.0f;
			return result;
		}
		for (auto& weight : result)
			weight /= static_cast<float>(total);
		return result;
	}

	using CellDiagonals = std::array<std::uint8_t, (GridSize - 1) * (GridSize - 1)>;
	using GridPoint = std::array<int, 2>;

	// Record actual triangle connectivity, not a guessed alternating diagonal.
	// A cell is accepted only when both complementary triangles are present.
	inline bool AddTriangle(std::array<std::uint8_t, (GridSize - 1) * (GridSize - 1)>& a_masks,
		const std::array<GridPoint, 3>& a_points)
	{
		const int x = std::min({ a_points[0][0], a_points[1][0], a_points[2][0] });
		const int y = std::min({ a_points[0][1], a_points[1][1], a_points[2][1] });
		if (x < 0 || y < 0 || x >= 16 || y >= 16)
			return false;
		unsigned corners = 0;
		for (const auto& point : a_points) {
			const int dx = point[0] - x, dy = point[1] - y;
			if (dx < 0 || dx > 1 || dy < 0 || dy > 1)
				return false;
			corners |= 1u << (dx + 2 * dy);
		}
		const unsigned bit = corners == 11 ? 1u : corners == 13 ? 2u :
		                                      corners == 7      ? 4u :
		                                      corners == 14     ? 8u :
		                                                          0u;
		if (!bit)
			return false;
		a_masks[y * 16 + x] |= static_cast<std::uint8_t>(bit);
		return true;
	}

	inline std::uint8_t DecodeDiagonal(std::uint8_t a_mask)
	{
		return a_mask == 3 ? 1 : a_mask == 12 ? 2 :
		                                        0;
	}

	inline std::array<float, 4> InterpolationWeights(float x, float y, std::uint8_t a_diagonal)
	{
		x = std::clamp(x, 0.0f, 1.0f);
		y = std::clamp(y, 0.0f, 1.0f);
		if (a_diagonal == 1)
			return x >= y ? std::array{ 1.0f - x, x - y, 0.0f, y } : std::array{ 1.0f - y, 0.0f, y - x, x };
		if (a_diagonal == 2)
			return x + y <= 1.0f ? std::array{ 1.0f - x - y, x, y, 0.0f } : std::array{ 0.0f, 1.0f - y, 1.0f - x, x + y - 1.0f };
		return { (1.0f - x) * (1.0f - y), x * (1.0f - y), (1.0f - x) * y, x * y };
	}

	// Retain the contribution of rigid and disabled materials in the denominator.
	inline float WeightedResponse(const MaterialWeights& a_weights, const MaterialWeights& a_response)
	{
		float result = 0.0f;
		for (std::size_t kind = 0; kind < Rigid; ++kind)
			result += a_weights[kind] * a_response[kind];
		return result;
	}
}
