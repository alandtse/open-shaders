#pragma once

#include "../../../package/Shaders/Common/IlluminationMaterialFlags.hlsli"
#include "Utils/StringUtils.h"

#include <algorithm>
#include <array>
#include <cmath>

namespace DX12
{
	/** @brief Test the current draw. The frame-wide activeReflections latch stays set after cubemap capture. */
	template <class DrawState>
	[[nodiscard]] constexpr bool IsIlluminationWorldDraw(const DrawState& state)
	{
		constexpr auto reflection = static_cast<uint32_t>(DrawState::ExtraShaderDescriptors::IsReflections);
		return state.inWorld && !state.isMapMenuOpen && !(state.permutationData.ExtraShaderDescriptor & reflection);
	}

	/** @brief Identifies a placed ocean wave by its animation rig. */
	[[nodiscard]] inline uint32_t IlluminationWaveRig(std::string_view root)
	{
		struct Rig
		{
			std::string_view name;
			uint32_t flags;
		};
		static constexpr std::array rigs{
			Rig{ "OceanWavesStraight", kIlluminationShoreWave },
			Rig{ "OceanWaveCurveOuter", kIlluminationShoreWave | kIlluminationCurvedShore }
		};
		for (const auto& rig : rigs)
			if (Util::IEquals(root, rig.name))
				return rig.flags;
		return 0;
	}

	/** @brief Matches the paired draws without claiming shared whitewater textures. */
	[[nodiscard]] inline uint32_t IlluminationShoreWave(std::string_view shape, std::string_view parent, std::string_view root, bool foam)
	{
		if (!Util::IEquals(shape, foam ? "WaterFoam" : "WATER") || !Util::IEquals(parent, "OceanWavesShaderIdle"))
			return 0;
		return IlluminationWaveRig(root);
	}

	/** @brief Return the spray's wave rig. Standalone churn effects share the same emitters. */
	template <class Node>
	[[nodiscard]] const Node* IlluminationShoreSplash(std::string_view shape, const Node* parent)
	{
		static constexpr std::array<std::string_view, 5> spray{ "pWaterSplashMid", "pWaterSplashFront", "pWaterSmall03", "PCloudSmoke07", "boundPush" };
		if (std::ranges::none_of(spray, [shape](auto name) { return Util::IEquals(shape, name); }))
			return nullptr;

		// The bounds mesh sits directly under the churn node. Emitters add two more levels.
		constexpr unsigned kMaxSplashParents = 4;
		for (unsigned depth = 0; parent && depth < kMaxSplashParents; ++depth, parent = parent->parent) {
			if (!Util::IEquals(parent->name, "WaveSplashAnim"))
				continue;
			const auto* base = parent->parent;
			const auto* rig = base && Util::IEquals(base->name, "OceanWavesBaseAnim") ? base->parent : nullptr;
			return rig && IlluminationWaveRig(rig->name) ? rig : nullptr;
		}
		return nullptr;
	}

	/** @brief Flags of a blended surface. Panes and bottles tint light, other blended surfaces only dim it. */
	[[nodiscard]] constexpr uint32_t TranslucentSurface(bool reflective)
	{
		return kIlluminationTranslucent | (reflective ? kIlluminationGlass : 0u);
	}

	/** @brief Stores the opacity of a blended surface as texture alpha would be. */
	[[nodiscard]] inline uint32_t TranslucentOpacity(float materialAlpha)
	{
		return std::isfinite(materialAlpha) ? uint32_t(std::clamp(materialAlpha, 0.f, 1.f) * float(kIlluminationOpacityScale) + 0.5f) :
		                                      kIlluminationOpacityScale;
	}

	/** @brief The NIF snow flag also requires projected UVs on legacy materials. */
	constexpr bool IlluminationProjectedSnow(uint64_t flags, bool projected)
	{
		constexpr uint64_t kSnowNifFlag = 1ull << 60;
		return projected && (flags & kSnowNifFlag) != 0;
	}

	/** @brief Classifies legacy diffuse maps without allocating a normalized path per draw. */
	[[nodiscard]] inline uint32_t IlluminationSurface(std::string_view path)
	{
		const auto slash = path.find_last_of("\\/");
		if (slash == std::string_view::npos || slash + 1 == path.size())
			return 0;
		const auto folder = path.substr(0, slash);
		const auto parent = folder.substr(folder.find_last_of("\\/") + 1);
		const auto file = path.substr(slash + 1);
		if (Util::IEquals(parent, "ice") || Util::IEquals(parent, "glaciers") || Util::IEquals(parent, "icecaves"))
			return kIlluminationIce;
		if (Util::IEquals(parent, "snow"))
			return kIlluminationSnow;
		if (Util::IEquals(parent, "landscape")) {
			if (Util::IStartsWith(file, "ice") || Util::IStartsWith(file, "glacier"))
				return kIlluminationIce;
			if (Util::IStartsWith(file, "snow"))
				return kIlluminationSnow;
		}
		return 0;
	}
}
