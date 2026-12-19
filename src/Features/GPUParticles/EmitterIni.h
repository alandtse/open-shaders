#pragma once

#include "Features/GPUParticles/FramePlan.h"
#include "Features/GPUParticles/RuntimeKernel.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <optional>
#include <string>
#include <string_view>

namespace GPUParticlesRuntime
{
	/** @brief How one preset's billboards look over their life; four evenly spaced keys each. */
	struct EmitterLook
	{
		std::array<float, 4> size = { 16.0f, 16.0f, 16.0f, 16.0f };
		std::array<std::array<float, 4>, 4> color = {};
		float softness = 0.0f;
		bool additive = true;
	};

	/** @brief One emitter INI, read: what the kernel, the emit and simulate passes and the draw each need. */
	struct EmitterDefinition
	{
		ArchetypeSummary summary;
		EmitterParams params;
		EmitterLook look;
	};

	namespace EmitterIniDetail
	{
		inline std::string_view Trim(std::string_view a_text)
		{
			const auto begin = a_text.find_first_not_of(" \t\r\n");
			if (begin == std::string_view::npos)
				return {};
			return a_text.substr(begin, a_text.find_last_not_of(" \t\r\n") - begin + 1);
		}

		inline bool EqualsNoCase(std::string_view a_left, std::string_view a_right)
		{
			if (a_left.size() != a_right.size())
				return false;
			for (size_t index = 0; index < a_left.size(); ++index) {
				const auto lower = [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; };
				if (lower(a_left[index]) != lower(a_right[index]))
					return false;
			}
			return true;
		}

		/** @brief A finite number within [a_min, a_max], or nothing. */
		inline std::optional<float> Number(std::string_view a_text, float a_min, float a_max)
		{
			a_text = Trim(a_text);
			float value = 0.0f;
			const auto [end, error] = std::from_chars(a_text.data(), a_text.data() + a_text.size(), value);
			if (error != std::errc{} || end != a_text.data() + a_text.size() || !std::isfinite(value))
				return std::nullopt;
			return std::clamp(value, a_min, a_max);
		}

		/** @brief Up to @p N comma separated finite numbers; fewer than @p a_least is nothing. */
		template <size_t N>
		std::optional<std::array<float, N>> Numbers(std::string_view a_text, size_t a_least, float a_min, float a_max, std::array<float, N> a_fill)
		{
			size_t count = 0;
			while (count < N) {
				const auto comma = a_text.find(',');
				const auto value = Number(a_text.substr(0, comma), a_min, a_max);
				if (!value)
					return std::nullopt;
				a_fill[count++] = *value;
				if (comma == std::string_view::npos)
					break;
				a_text.remove_prefix(comma + 1);
				if (count == N)
					return std::nullopt;
			}
			return count >= a_least ? std::optional(a_fill) : std::nullopt;
		}
	}

	/**
	 * @brief Reads one emitter INI through @p a_get, called as (section, key) and returning the value text or null.
	 * A number that is missing, unreadable or not finite keeps its default; values are clamped into their range.
	 * @return Nothing when the INI names no emitter, or asks for a render mode or shape this build does not draw.
	 */
	template <class Get>
	std::optional<EmitterDefinition> ParseEmitter(Get&& a_get)
	{
		using namespace EmitterIniDetail;
		const auto text = [&](const char* a_section, const char* a_key) -> std::string_view {
			const char* value = a_get(a_section, a_key);
			return value ? Trim(value) : std::string_view{};
		};
		const auto number = [&](const char* a_section, const char* a_key, float a_default, float a_min, float a_max) {
			const auto value = text(a_section, a_key);
			return value.empty() ? a_default : Number(value, a_min, a_max).value_or(a_default);
		};
		const auto vector3 = [&](const char* a_section, const char* a_key, const float (&a_default)[3], float (&a_out)[3]) {
			const auto value = text(a_section, a_key);
			const auto parsed = value.empty() ? std::nullopt : Numbers<3>(value, 3, -1e6f, 1e6f, { a_default[0], a_default[1], a_default[2] });
			for (size_t index = 0; index < 3; ++index)
				a_out[index] = parsed ? (*parsed)[index] : a_default[index];
		};

		EmitterDefinition out;
		const auto name = text("Emitter", "Name");
		const auto mode = text("Emitter", "RenderMode");
		if (name.empty() || (!mode.empty() && !EqualsNoCase(mode, "Billboard")))
			return std::nullopt;
		out.summary.name = std::string(name);
		out.summary.requestedQuota = static_cast<uint32_t>(number("Emitter", "MaxParticles", 1024.0f, 1.0f, 65536.0f));
		const auto blend = text("Emitter", "BlendMode");
		out.look.additive = blend.empty() || EqualsNoCase(blend, "Additive");
		if (!out.look.additive && !EqualsNoCase(blend, "Alpha") && !EqualsNoCase(blend, "Premultiplied") && !EqualsNoCase(blend, "Premult"))
			return std::nullopt;

		auto& p = out.params;
		p.rate = number("Emission", "SpawnRate", 0.0f, 0.0f, 1e6f);
		p.maxPerFrame = static_cast<uint32_t>(number("Emission", "MaxSpawnPerFrame", 64.0f, 1.0f, 65536.0f));
		p.lifeMin = number("Life", "LifeMin", 1.0f, 0.01f, 3600.0f);
		p.lifeMax = std::max(number("Life", "LifeMax", p.lifeMin, 0.01f, 3600.0f), p.lifeMin);
		out.summary.lifeMax = p.lifeMax;

		const auto shape = text("Shape", "Type");
		static constexpr std::array<std::pair<std::string_view, uint32_t>, 5> kShapes{ { { "Sphere", 0u }, { "Point", 0u }, { "Box", 1u }, { "Cone", 2u },
			{ "Cylinder", 3u } } };
		const auto kind = std::ranges::find_if(kShapes, [&](const auto& a_kind) { return shape.empty() || EqualsNoCase(shape, a_kind.first); });
		if (kind == kShapes.end())
			return std::nullopt;
		p.shapeType = kind->second;
		const bool point = EqualsNoCase(shape, "Point");
		p.radius = point ? 0.0f : number("Shape", "Radius", 0.0f, 0.0f, 1e5f);
		p.height = number("Shape", "Height", 0.0f, 0.0f, 1e5f);
		const float angle = number("Shape", "Angle", 0.0f, 0.0f, 85.0f);
		if (p.shapeType == 2u && angle > 0.0f && p.height > 0.0f)
			p.radius = p.height * std::tan(angle * 3.14159265358979323846f / 180.0f);
		const float zero[3] = {};
		vector3("Shape", "HalfExtents", zero, p.halfExtents);
		for (auto& extent : p.halfExtents)
			extent = std::max(extent, 0.0f);
		p.surfaceBias = number("Shape", "SurfaceBias", 0.5f, 0.0f, 1.0f);
		const auto shapeMode = text("Shape", "Mode");
		bool volume = shapeMode.empty();
		bool surface = false;
		for (size_t start = 0; start <= shapeMode.size();) {
			const size_t end = std::min(shapeMode.find_first_of("|, ", start), shapeMode.size());
			const auto word = Trim(shapeMode.substr(start, end - start));
			volume |= EqualsNoCase(word, "Volume") || EqualsNoCase(word, "Both");
			surface |= EqualsNoCase(word, "Surface") || EqualsNoCase(word, "Both");
			start = end + 1;
		}
		p.shapeMode = (volume ? 1u : 0u) | (surface ? 2u : 0u);
		if (p.shapeMode == 0u)
			p.shapeMode = 1u;

		p.speedMin = number("Velocity", "SpeedMin", 0.0f, -1e5f, 1e5f);
		p.speedMax = number("Velocity", "SpeedMax", p.speedMin, -1e5f, 1e5f);
		p.spread = number("Velocity", "Spread", 0.0f, 0.0f, 1.0f);
		const float up[3] = { 0.0f, 0.0f, 1.0f };
		vector3("Velocity", "Direction", up, p.direction);
		vector3("Forces", "Gravity", zero, p.gravity);

		auto& look = out.look;
		const float sizeStart = number("Appearance", "SizeStart", look.size[0], 0.0f, 1e5f);
		const float sizeEnd = number("Appearance", "SizeEnd", look.size[3], 0.0f, 1e5f);
		look.size = { sizeStart, sizeStart, sizeEnd, sizeEnd };
		static constexpr std::array<const char*, 4> kSizeKeys{ "Size0", "Size1", "Size2", "Size3" };
		static constexpr std::array<const char*, 4> kColorKeys{ "Color0", "Color1", "Color2", "Color3" };
		for (size_t index = 0; index < 4; ++index)
			look.size[index] = number("Appearance", kSizeKeys[index], look.size[index], 0.0f, 1e5f);
		const auto color = [&](const char* a_key, const std::array<float, 4>& a_default) {
			const auto value = text("Appearance", a_key);
			const auto parsed = value.empty() ? std::nullopt : Numbers<4>(value, 3, 0.0f, 255.0f, { 255.0f, 255.0f, 255.0f, 255.0f });
			if (!parsed)
				return a_default;
			return std::array<float, 4>{ (*parsed)[0] / 255.0f, (*parsed)[1] / 255.0f, (*parsed)[2] / 255.0f, (*parsed)[3] / 255.0f };
		};
		const std::array<float, 4> white = { 1.0f, 1.0f, 1.0f, 1.0f };
		const auto start = color("ColorStart", white);
		const auto end = color("ColorEnd", white);
		look.color = { start, start, end, end };
		for (size_t index = 0; index < 4; ++index)
			look.color[index] = color(kColorKeys[index], look.color[index]);
		look.softness = number("Appearance", "Softness", 0.0f, 0.0f, 1e5f);
		return out;
	}
}
