#pragma once

#include <cmath>
#include <limits>
#include <numbers>

namespace ScreenSpacePhysicalParticles
{
	struct WaterRippleInputs
	{
		float4 mapping{};  // World center XY, inverse width, water height; zero width disables sampling.
		ID3D11ShaderResourceView* view{};
	};

	/** @brief The nearest water displacement surface's mapping and view, or zeroed inputs when none is available. */
	inline WaterRippleInputs GetWaterRipples()
	{
		auto* water = RE::TESWaterSystem::GetSingleton();
		auto* player = globals::game::player;
		auto* renderer = globals::game::renderer;
		if (!water || !water->enabled || !player || !renderer)
			return {};
		auto* view = Util::AsReal(renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kWATER_DISPLACEMENT].SRV);
		if (!view)
			return {};
		WaterRippleInputs result;
		float nearest = std::numeric_limits<float>::max();
		const auto position = player->GetPosition();
		const RE::BSSpinLockGuard guard(water->lock);
		for (const auto& surface : water->waterDisplacement) {
			if (!surface || !surface->displacementGeometry)
				continue;
			const auto& geometry = *surface->displacementGeometry;
			const float width = geometry.worldBound.radius * std::numbers::sqrt2_v<float>;
			const float distance = std::abs(position.z - surface->waterHeight);
			if (!std::isfinite(width) || width <= 0 || !std::isfinite(distance) || distance >= nearest)
				continue;
			result = { { geometry.world.translate.x, geometry.world.translate.y, 1.0F / width, surface->waterHeight }, view };
			nearest = distance;
		}
		return result;
	}
}
