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
		/** @brief Attach the last completed supplemental snapshot without scanning the world. */
		std::shared_ptr<const DX12::Grid> Attach(std::shared_ptr<const DX12::Grid> grid);
		/** @brief Capture the next snapshot after the current shadow offer has been consumed. */
		void Capture(uint32_t frame, const DX12::IlluminationSettings& settings);
		/** @brief Drops old world snapshots without blocking on owned decode jobs. */
		void Reset()
		{
			pendingGrid.reset();
			state.reset();
		}

	private:
		struct State;
		std::shared_ptr<State> state;
		std::shared_ptr<const DX12::Grid> pendingGrid;
	};
}
