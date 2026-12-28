#pragma once

#include "../../../package/Shaders/Common/IlluminationMaterialFlags.hlsli"
#include "Utils/StringUtils.h"

#include <array>

namespace DX12
{
	/** @brief Matches the paired draws of an animated ocean wave without claiming shared whitewater textures. */
	[[nodiscard]] inline uint32_t IlluminationShoreWave(std::string_view shape, std::string_view parent, std::string_view root, bool foam)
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
		if (!Util::IEquals(shape, foam ? "WaterFoam" : "WATER") || !Util::IEquals(parent, "OceanWavesShaderIdle"))
			return 0;
		for (const auto& rig : rigs)
			if (Util::IEquals(root, rig.name))
				return rig.flags;
		return 0;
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
