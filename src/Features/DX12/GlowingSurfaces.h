#pragma once

#include "GlowingSurfacePolicy.h"

#include <memory>
#include <unordered_map>

namespace DX12
{
	struct Shape;
	struct Grid;
}

namespace DX12Native
{
	struct SceneInputs;

	/** @brief A glowing object that can move: its mesh in model space and its current placement. */
	struct GlowingMover
	{
		std::shared_ptr<const DX12::Shape> shape;
		std::array<float, 12> transform;
	};

	/** @brief Finds the glowing surfaces of an interior on a worker and offers them as lamps. */
	class GlowingSurfaces
	{
	public:
		using Emitters = std::vector<GlowEmitter>;
		GlowingSurfaces();
		/** @brief Places the moving lamps, and starts a search for new surfaces or textures that were still loading. Render thread only. */
		void Update(const std::shared_ptr<const SceneInputs>& inputs, const std::vector<GlowingMover>& movers, uint32_t scope, uint32_t frame,
			std::shared_ptr<const DX12::Grid> grid = {});
		/** @brief Drops the lamps and any failure. */
		void Reset();
		/** @brief Returns the last complete result, or null. */
		std::shared_ptr<const Emitters> Get() const;

	private:
		struct State;
		struct MovingGlow;
		void Publish(const std::vector<GlowingMover>& movers);
		std::shared_ptr<State> state;
		std::unordered_map<const DX12::Shape*, std::shared_ptr<MovingGlow>> moving;
		std::atomic<std::shared_ptr<const Emitters>> published;
		std::weak_ptr<const DX12::Grid> observed;
		uint32_t observedScope = 0, lastAttempt = 0;
	};
}
