#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <span>

namespace ScreenSpacePhysicalParticles::Native
{
	inline constexpr unsigned kMaterialLimit = 256;
	inline constexpr unsigned kPhysicsLimit = 1024;
	inline constexpr unsigned kPendingLimit = 16384;
	inline constexpr unsigned kScaleSamples = 128;

	struct Color
	{
		float r{}, g{}, b{}, a{};
	};

	struct ColorCurve
	{
		Color colors[3]{};
		float fadeIn{}, fadeOut{}, color1End{}, color2Start{}, color2End{}, color3Start{};
	};
	static_assert(sizeof(ColorCurve) == 72);

	inline unsigned PaletteFlags(bool color, bool alpha, bool hasPath)
	{
		return hasPath ? (color ? 1U : 0U) | (alpha ? 2U : 0U) : 0U;
	}

	inline unsigned CopyScaleCurve(std::span<const float> source,
		std::array<float, kScaleSamples>& destination, float& maximum)
	{
		if (source.empty())
			return 0;
		float peak = 0;
		for (const float value : source) {
			if (!std::isfinite(value) || value < 0)
				return 0;
			peak = std::max(peak, value);
		}
		destination.fill(0);
		const auto count = static_cast<unsigned>(std::min(source.size(), destination.size()));
		if (source.size() <= destination.size()) {
			std::copy(source.begin(), source.end(), destination.begin());
		} else {
			const double step = double(source.size() - 1) / double(count - 1);
			for (unsigned i = 0; i + 1 < count; ++i) {
				const double location = double(i) * step;
				const auto a = static_cast<std::size_t>(location);
				destination[i] = source[a] + (source[a + 1] - source[a]) * static_cast<float>(location - a);
			}
			destination[count - 1] = source.back();
		}
		maximum = std::max(maximum, peak);
		return count;
	}

	inline Color EvaluateColor(const ColorCurve& curve, float age)
	{
		age = std::clamp(age, 0.0F, 1.0F);
		auto result = curve.colors[1];
		auto mixRGB = [&](const Color& a, const Color& b, float t) {
			result.r = std::lerp(a.r, b.r, t);
			result.g = std::lerp(a.g, b.g, t);
			result.b = std::lerp(a.b, b.b, t);
		};
		if (curve.color2Start > curve.color1End && age < curve.color2Start)
			mixRGB(curve.colors[0], curve.colors[1], std::clamp((age - curve.color1End) / (curve.color2Start - curve.color1End), 0.0F, 1.0F));
		else if (curve.color3Start > curve.color2End && age > curve.color2End)
			mixRGB(curve.colors[1], curve.colors[2], std::clamp((age - curve.color2End) / (curve.color3Start - curve.color2End), 0.0F, 1.0F));
		if (curve.fadeOut > 0 && curve.fadeOut < 1 && age > curve.fadeOut)
			result.a = std::lerp(curve.colors[1].a, curve.colors[2].a, (age - curve.fadeOut) / (1 - curve.fadeOut));
		else if (curve.fadeIn > 0 && age < curve.fadeIn)
			result.a = std::lerp(curve.colors[0].a, curve.colors[1].a, age / curve.fadeIn);
		return result;
	}

	// Packs RGB into an exactly representable numeric float, never a NaN bit pattern.
	inline std::uint32_t PackRGB(Color color)
	{
		auto byte = [](float x) { return static_cast<std::uint32_t>(std::clamp(x, 0.0F, 1.0F) * 255.0F + 0.5F); };
		return byte(color.r) | (byte(color.g) << 8) | (byte(color.b) << 16);
	}
}
