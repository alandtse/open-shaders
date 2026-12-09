#pragma once

#include "ClusteredLightData.h"

#include <array>

namespace ClusteredLighting
{
	/** @brief True when a clustered-light renderer owns the session. */
	bool IsActive();
	/** @brief Shared shader constants from the active light owner. */
	PerFrame GetActiveFrameData();
	/** @brief Whether forward hair consumes deferred directional visibility. */
	bool SunLitHairEnabled();
	/** @brief Resources for the active owner's shader layout at t35 through t37. */
	std::array<ID3D11ShaderResourceView*, 3> GetActiveClusterViews();
	bool SupportsLocalVolumeLights();
	std::array<ID3D11ShaderResourceView*, 3> GetVolumeClusterViews();
	bool HasVolumeClusterViews(const std::array<ID3D11ShaderResourceView*, 3>& views);
	bool BindActiveVolumeShadowResourcesCS();
}
