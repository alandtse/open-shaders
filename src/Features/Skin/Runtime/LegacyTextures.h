#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <dxgiformat.h>
#include <string>
#include <string_view>

// Standard library only: the tests build this header without the engine.
namespace SkinLegacy
{
	/// Controls and wet, in the order of `SkinMaterials::TextureNames`.
	inline constexpr size_t SlotCount = 2;
	/// A texture with either side this small is a placeholder, not an authored map.
	inline constexpr size_t PlaceholderSize = 32;
	/// Wet material flag that selects the legacy decode; mirrored by Lighting.hlsl.
	inline constexpr float WetFlag = 2.0f;
	/// Lowest 8-bit alpha still read as opaque when classifying a grayscale map; mirrored by Lighting.hlsl.
	inline constexpr uint8_t GrayscaleMinAlpha = 253;
	/// Largest 8-bit spread between color channels still read as gray (BC1/BC3 round them unevenly);
	/// mirrored by Lighting.hlsl.
	inline constexpr uint8_t GrayscaleMaxSpread = 8;
	inline constexpr std::string_view WetSuffix = "_wet.dds";
	using Paths = std::array<std::string, SlotCount>;

	inline constexpr bool IsPlaceholder(size_t a_width, size_t a_height)
	{
		return a_width <= PlaceholderSize || a_height <= PlaceholderSize;
	}

	/// Formats a material may name; auto-found files accept a few older ones too.
	inline constexpr bool IsNamedFormat(DXGI_FORMAT a_format)
	{
		switch (a_format) {
		case DXGI_FORMAT_R8G8B8A8_UNORM:
		case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
		case DXGI_FORMAT_B8G8R8A8_UNORM:
		case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
		case DXGI_FORMAT_BC1_UNORM:
		case DXGI_FORMAT_BC1_UNORM_SRGB:
		case DXGI_FORMAT_BC2_UNORM:
		case DXGI_FORMAT_BC2_UNORM_SRGB:
		case DXGI_FORMAT_BC3_UNORM:
		case DXGI_FORMAT_BC3_UNORM_SRGB:
		case DXGI_FORMAT_BC5_UNORM:
		case DXGI_FORMAT_BC7_UNORM:
		case DXGI_FORMAT_BC7_UNORM_SRGB:
			return true;
		default:
			return false;
		}
	}

	/// Whether a pixel reads as a grayscale wet map's; the same test Lighting.hlsl applies.
	inline constexpr bool IsGrayscalePixel(uint8_t a_r, uint8_t a_g, uint8_t a_b, uint8_t a_a)
	{
		const bool redOnly = a_g == 0 && a_b == 0;
		const int spread = std::max({ a_r, a_g, a_b }) - std::min({ a_r, a_g, a_b });
		return redOnly || (spread <= GrayscaleMaxSpread && a_a >= GrayscaleMinAlpha);
	}

	/**
	 * @brief Names the companion textures of a shape.
	 * @param a_specular Lower-case specular texture path; empty when the material has no specular texture.
	 * @param a_normal Lower-case normal texture path, used when the specular path does not end in `_s.dds`.
	 */
	inline Paths DerivePaths(std::string_view a_specular, std::string_view a_normal)
	{
		std::string_view base;
		const auto strip = [&](std::string_view a_path, std::string_view a_suffix) {
			if (!base.empty() || !a_path.ends_with(a_suffix))
				return;
			base = a_path.substr(0, a_path.size() - a_suffix.size());
		};
		strip(a_specular, "_s.dds");
		strip(a_normal, "_n.dds");
		strip(a_normal, "_msn.dds");
		strip(a_normal, ".dds");
		if (base.empty())
			return {};
		return { std::string(base) + "_rfaos.dds", std::string(base) + std::string(WetSuffix) };
	}
}
