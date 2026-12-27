#pragma once

#include "IlluminationFilter.h"

namespace DX12Native
{
	/** @brief Owns histories for one immutable set of illumination targets. */
	class IlluminationRegeneration
	{
	public:
		/** @brief Preserve raw signals on failure and return the regenerated bit mask. Retain the submission through its GPU fence. */
		uint32_t Record(ID3D12Device* device, ID3D12GraphicsCommandList* commands,
			const IlluminationFilterInputs& inputs, std::shared_ptr<void>& retain) noexcept;

	private:
		struct State;
		std::shared_ptr<State> active;
	};
}
