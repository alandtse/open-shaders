#pragma once

#include "IlluminationFilter.h"

namespace DX12Native
{
	/** @brief Owns GI regeneration history for one immutable set of illumination targets. */
	class IlluminationRegeneration
	{
	public:
		/** @brief Return kHitGI on success or preserve raw GI on failure. Retain the submission through its GPU fence. */
		uint32_t Record(ID3D12Device* device, ID3D12GraphicsCommandList* commands,
			const IlluminationFilterInputs& inputs, std::shared_ptr<void>& retain) noexcept;

	private:
		struct State;
		std::shared_ptr<State> active;
		FilterRetry retry;
	};
}
