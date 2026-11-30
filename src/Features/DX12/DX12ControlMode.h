#pragma once

#include <algorithm>

namespace DX12
{
	// Persisted mode IDs; keep these stable independently of dropdown order.
	enum class ControlMode : int
	{
		ShadowOffload = 0,
		RasterComparison = 1,
		FullRT = 2,
		Overdrive = 3
	};

	constexpr ControlMode SanitizeControlMode(int mode, bool developerMode)
	{
		if (mode == static_cast<int>(ControlMode::Overdrive))
			return ControlMode::Overdrive;
		if (mode == static_cast<int>(ControlMode::RasterComparison) && developerMode)
			return ControlMode::RasterComparison;
		return ControlMode::FullRT;
	}
}
