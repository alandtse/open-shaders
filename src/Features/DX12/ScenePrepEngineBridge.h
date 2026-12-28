#pragma once

#include "RE/N/NiNode.h"
#include "RE/N/NiSwitchNode.h"
#include "ScenePrepMath.h"

namespace DX12
{
	inline constexpr uint32_t kMaxSceneGraphDepth = 32;

	/** @brief Visit the selected switch child or all ordinary children, marking switch edges for path capture. */
	template <class Visit>
	void ForEachDrawnChild(RE::NiNode& node, Visit&& visit)
	{
		const auto& children = node.GetChildren();
		if (auto* selector = node.AsSwitchNode()) {
			const auto active = selector->GetSwitchRuntimeData().index;
			if (active >= 0 && static_cast<size_t>(active) < children.free_idx())
				visit(children[static_cast<uint16_t>(active)].get(), true);
			return;
		}
		for (const auto& child : children)
			visit(child.get(), false);
	}

	/** @brief Converts an engine NiTransform to the preparation affine representation. */
	[[nodiscard]] inline AffineTransform FromNiTransform(const RE::NiTransform& a_source) noexcept
	{
		AffineTransform result;
		for (size_t r = 0; r < 3; ++r)
			for (size_t c = 0; c < 3; ++c)
				result.rotate[r][c] = a_source.rotate.entry[r][c];
		result.translate = float3{ a_source.translate.x, a_source.translate.y, a_source.translate.z };
		result.scale = a_source.scale;
		return result;
	}
}
