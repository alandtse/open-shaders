#pragma once

#include "Deferred.h"

#include "RE/B/BSShaderRenderTargets.h"
#include "RE/R/RenderTargetData.h"
#include "Utils/D3D.h"

#include <algorithm>
#include <cstddef>

namespace ScreenSpacePhysicalParticles
{
	inline constexpr std::size_t kDeferredTargetCount = 8;

	/**
	 * @brief Collects the deferred G-buffer render target views an SSPP deferred draw writes.
	 * @param a_targets The renderer's render target array.
	 * @param a_mainTarget Target that receives the shaded colour, kMAIN or the forward target.
	 * @param a_views Receives the eight views in the order of the PixelOutput MRT slots.
	 * @return False when any view is null.
	 */
	inline bool GetDeferredTargetViews(RE::BSGraphics::RenderTargetData* a_targets, RE::RENDER_TARGET a_mainTarget,
		ID3D11RenderTargetView* (&a_views)[kDeferredTargetCount])
	{
		a_views[0] = Util::AsReal(a_targets[a_mainTarget].RTV);
		a_views[1] = Util::AsReal(a_targets[RE::RENDER_TARGETS::kMOTION_VECTOR].RTV);
		a_views[2] = Util::AsReal(a_targets[NORMALROUGHNESS].RTV);
		a_views[3] = Util::AsReal(a_targets[ALBEDO].RTV);
		a_views[4] = Util::AsReal(a_targets[SPECULAR].RTV);
		a_views[5] = Util::AsReal(a_targets[REFLECTANCE].RTV);
		a_views[6] = Util::AsReal(a_targets[MASKS].RTV);
		a_views[7] = Util::AsReal(a_targets[MASKS2].RTV);
		return std::ranges::none_of(a_views, [](auto* a_view) { return a_view == nullptr; });
	}
}
