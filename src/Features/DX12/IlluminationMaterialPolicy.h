#pragma once

#include "../../../package/Shaders/Common/IlluminationMaterialFlags.hlsli"
#include "Utils/StringUtils.h"

namespace DX12
{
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
