#pragma once

#include "ClusteredLightData.h"

#include <array>
#include <utility>
#include <vector>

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
	/** @brief Accepts records alone only when the native shader uses direct indexing. */
	bool HasActiveLightData(const std::array<ID3D11ShaderResourceView*, 3>& views);
	/** @brief Defines that compile a standalone shader against the active owner's light layout. */
	void AppendShaderDefines(std::vector<std::pair<const char*, const char*>>& defines);
	/** @brief Bind local shadow maps for volumetric receivers; false when the active owner has none. */
	bool BindActiveVolumeShadowResourcesCS();
}
