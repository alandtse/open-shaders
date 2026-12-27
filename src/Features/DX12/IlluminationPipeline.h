#pragma once

#include <cstdint>
#include <d3d12.h>
#include <memory>
#include <winrt/base.h>

namespace DX12Native
{
	/** @brief One ray generation program shares the scene and hit group across both indirect signals. */
	class IlluminationPipeline
	{
	public:
		/** @brief Queue DXR creation once and report when the state object and identifier table are available. */
		bool Ready(const winrt::com_ptr<ID3D12Device>& device, const winrt::com_ptr<ID3D12RootSignature>& root);
		/** @brief Trace the active signals over the receiver grid in one dispatch. */
		void Dispatch(ID3D12GraphicsCommandList4* commands, uint32_t width, uint32_t height) const;

	private:
		struct State;
		std::shared_ptr<State> active;
	};
}
