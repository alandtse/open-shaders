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

	constexpr ControlMode SanitizeControlMode(int /*mode*/, bool /*developerMode*/)
	{
		return ControlMode::Overdrive;
	}
}
