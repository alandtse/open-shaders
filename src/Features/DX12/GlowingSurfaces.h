#pragma once

#include "GlowingSurfacePolicy.h"

#include <memory>

namespace DX12Native
{
	struct SceneInputs;

	/** @brief Finds the glowing surfaces of an interior on a worker and offers them as lamps. */
	class GlowingSurfaces
	{
	public:
		using Emitters = std::vector<GlowEmitter>;
		GlowingSurfaces();
		/** @brief Starts a search when the scene changed or a texture was still loading. Render thread only. */
		void Update(const std::shared_ptr<const SceneInputs>& inputs, uint32_t scope, uint32_t frame);
		/** @brief Drops the lamps and any failure. */
		void Reset();
		/** @brief Returns the last complete result, or null. */
		std::shared_ptr<const Emitters> Get() const;

	private:
		struct State;
		std::shared_ptr<State> state;
		std::weak_ptr<const SceneInputs> observed;
		uint32_t observedScope = 0, lastAttempt = 0;
	};
}
