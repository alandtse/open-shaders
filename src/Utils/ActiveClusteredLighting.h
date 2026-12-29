#pragma once

#include "ClusteredLightData.h"

#include <array>
#include <utility>
#include <vector>

namespace ClusteredLighting
{
	/** @brief Select native lighting once at boot, before installing hooks or starting rendering. */
	void SelectNativeRenderer();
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
	/** @brief Binds traced visibility for a compute pass that shades clustered lights, or clears its slots. */
	void BindTracedVisibilityCompute(ID3D11DeviceContext* context);
	/** @brief Binds traced visibility for a pixel pass with isolated state, or clears its slots. */
	void BindTracedVisibilityPixel(ID3D11DeviceContext* context);
	/** @brief Defines that compile a standalone shader against the active owner's light layout. */
	void AppendShaderDefines(std::vector<std::pair<const char*, const char*>>& defines);
}
