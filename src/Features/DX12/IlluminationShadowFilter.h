#pragma once

#include "IlluminationFilter.h"

namespace DX12Native
{
	struct ShadowMaskFrame;
	struct ShadowTraceControls;

	/** @brief Reconstruct local and dominant visibility together before the DX11 lighting pass. */
	class IlluminationShadowFilter : private IlluminationFilter
	{
	public:
		explicit IlluminationShadowFilter(ID3D12Device* device);
		/** @brief Publish full-resolution visibility metadata in the final mask slice. */
		void Record(ID3D12GraphicsCommandList4* commands, ShadowMaskFrame& slot, const ShadowTraceControls& controls);

	private:
		struct State;
		std::shared_ptr<State> active;
		winrt::com_ptr<ID3D12Device> device;
	};
}
