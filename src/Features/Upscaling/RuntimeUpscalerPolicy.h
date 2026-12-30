#pragma once

#include "Utils/MathUtils.h"

namespace RuntimeUpscalerPolicy
{
	inline constexpr Util::Range kExposure{ 0.125f, 8.f };
	inline constexpr float kNeutralExposure = 1.f;

	/** @brief The runtime provider can also run without the DX12 renderer, where exposure stays automatic. */
	constexpr bool UseAutoExposure(bool a_dx12Active, bool a_automatic)
	{
		return !a_dx12Active || a_automatic;
	}

	/** @brief Limit manual FSR exposure to three stops on either side of neutral. */
	constexpr float ManualExposure(float a_value)
	{
		return Util::ClampFinite(a_value, kExposure.minimum, kExposure.maximum, kNeutralExposure);
	}

	/** @brief Whether FSR dispatches through the D3D12 runtime provider instead of the D3D11 host SDK. */
	constexpr bool UseRuntimeProvider(bool a_providerPresent, bool a_amdAdapter, bool a_upgradeSelected)
	{
		return a_providerPresent && (a_amdAdapter || a_upgradeSelected);
	}

	/**
	 * @brief Whether the upgrade probe must release the D3D12 device it created.
	 * @param a_createdByProbe False when another consumer created the device first and still owns it.
	 * @param a_quarantined True after a provider fault, which leaves releasing its device unsafe.
	 */
	constexpr bool ReleaseProbeDevice(bool a_createdByProbe, bool a_quarantined, bool a_useRuntimeProvider)
	{
		return a_createdByProbe && !a_quarantined && !a_useRuntimeProvider;
	}
}
