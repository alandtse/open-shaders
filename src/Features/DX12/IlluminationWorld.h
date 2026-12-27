#pragma once

#include <cstdint>
#include <memory>

namespace DX12
{
	struct Grid;
	struct IlluminationSettings;
}

namespace DX12Native
{
	/** @brief Augments the shared static TLAS with streamed world geometry for secondary rays only. */
	class IlluminationWorld
	{
	public:
		/** @brief Snapshots live sources on the render thread and consumes completed CPU decodes. */
		std::shared_ptr<const DX12::Grid> Update(std::shared_ptr<const DX12::Grid> grid, uint32_t frame,
			const DX12::IlluminationSettings& settings);
		/** @brief Drops old world snapshots without blocking on owned decode jobs. */
		void Reset() { state.reset(); }

	private:
		struct State;
		std::shared_ptr<State> state;
	};
}
