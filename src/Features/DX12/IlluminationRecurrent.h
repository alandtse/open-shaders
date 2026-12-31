#pragma once

#include "IlluminationFilter.h"
#include "RaytracedIllumination.h"

namespace DX12Native
{
	/** @brief Denoises indirect light with short blurs that feed the next frame, so noise fades over time without a wide filter. */
	class IlluminationRecurrent
	{
	public:
		/**
		 * @brief Filter the requested signals and publish their views.
		 * @return The signals handled. Zero on failure leaves the raw views in place.
		 */
		uint32_t Record(const GraphicsBackend& backend, ID3D12GraphicsCommandList* commands,
			const IlluminationFilterInputs& inputs, IlluminationOutputs& outputs, std::shared_ptr<void>& retain);

	private:
		struct State;
		std::shared_ptr<State> active;
		FilterRetry retry;
	};
}
