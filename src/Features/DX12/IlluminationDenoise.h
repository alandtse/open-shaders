#pragma once

#include "IlluminationFilter.h"
#include "RaytracedIllumination.h"

namespace DX12Native
{
	/** @brief Two histories keyed to the lifetime of one set of raw illumination surfaces. */
	class IlluminationDenoise
	{
	public:
		/** @brief Publish filtered views for requested signals and keep the raw views on allocation failure. Channels another filter finished pass through. */
		void Record(const GraphicsBackend& backend, ID3D12GraphicsCommandList* commands,
			const IlluminationFilterInputs& inputs, uint32_t finished, IlluminationOutputs& outputs, std::shared_ptr<void>& retain);

	private:
		struct State;
		std::shared_ptr<State> active;
		FilterRetry retry;
	};
}
