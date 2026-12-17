#pragma once
#include <charconv>
#include <cstdint>
#include <optional>
#include <string_view>

namespace WaterFlowmapLayout
{
	constexpr std::uint32_t TexelsPerCell = 64;
	constexpr std::uint32_t MipCount = 6;
	constexpr std::uint32_t FullMipCount = 7;
	constexpr std::uint32_t MaxSourceFileBytes = 148 + 2 * TexelsPerCell * TexelsPerCell * 16;

	/** @brief Bounds a single-cell DDS before decoding or allocating its texels. */
	constexpr bool ValidSourceLayout(std::uint64_t width, std::uint64_t height, std::uint64_t depth,
		std::uint64_t arraySize, std::uint64_t mipLevels, bool useMips) noexcept
	{
		return width == TexelsPerCell && height == TexelsPerCell && depth == 1 && arraySize == 1 &&
		       mipLevels >= (useMips ? MipCount : 1) && mipLevels <= FullMipCount;
	}
	constexpr std::int32_t MaxCells = 16384 / TexelsPerCell;

	/** @brief Checks cell bounds against the 64-texel D3D11 flowmap capacity. */
	constexpr bool ValidCells(std::int32_t width, std::int32_t height) noexcept
	{
		return width > 0 && height > 0 && width <= MaxCells && height <= MaxCells;
	}

	struct Layout
	{
		std::int32_t width, height, offsetX, offsetY;
	};

	/** Parses only generated atlas names, including the original unversioned format. */
	inline std::optional<Layout> ParseFilename(std::string_view name, std::int32_t maxOffset)
	{
		constexpr std::string_view prefix = "Tamriel-Flowmap.";
		constexpr std::string_view suffix = ".dds";
		if (name.size() <= prefix.size() + suffix.size() || !name.starts_with(prefix) || !name.ends_with(suffix))
			return std::nullopt;

		const auto* cursor = name.data() + prefix.size();
		const auto* end = name.data() + name.size() - suffix.size();
		Layout layout{};
		for (auto* field : { &layout.width, &layout.height, &layout.offsetX, &layout.offsetY }) {
			if (field != &layout.width && (cursor == end || *cursor++ != '.'))
				return std::nullopt;
			const auto [next, error] = std::from_chars(cursor, end, *field);
			if (error != std::errc{})
				return std::nullopt;
			cursor = next;
		}
		if (cursor != end) {
			if (*cursor++ != '.' || end - cursor != 16)
				return std::nullopt;
			std::uint64_t generation{};
			const auto [next, error] = std::from_chars(cursor, end, generation, 16);
			if (error != std::errc{} || next != end)
				return std::nullopt;
		}
		if (!ValidCells(layout.width, layout.height) ||
			layout.offsetX < -maxOffset || layout.offsetX > maxOffset ||
			layout.offsetY < -maxOffset || layout.offsetY > maxOffset)
			return std::nullopt;
		return layout;
	}

	/** @brief Accepts the full flowmap or one of its supported mip reductions. */
	constexpr bool MatchesTexture(std::uint32_t width, std::uint32_t height,
		std::int32_t cellsX, std::int32_t cellsY) noexcept
	{
		if (!ValidCells(cellsX, cellsY))
			return false;
		for (std::uint32_t mip = 0; mip < MipCount; ++mip) {
			if (width == (static_cast<std::uint32_t>(cellsX) * TexelsPerCell >> mip) &&
				height == (static_cast<std::uint32_t>(cellsY) * TexelsPerCell >> mip))
				return true;
		}
		return false;
	}
}
