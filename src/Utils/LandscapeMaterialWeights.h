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

	// Retain the contribution of rigid and disabled materials in the denominator.
	inline float WeightedResponse(const MaterialWeights& a_weights, const MaterialWeights& a_response)
	{
		float result = 0.0f;
		for (std::size_t kind = 0; kind < Rigid; ++kind)
			result += a_weights[kind] * a_response[kind];
		return result;
	}
}
