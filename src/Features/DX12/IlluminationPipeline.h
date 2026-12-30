#pragma once

#include <cstdint>
#include <d3d12.h>
#include <memory>
#include <winrt/base.h>

namespace DX12Native
{
	/** @brief DXR state object and identifier table for a single ray generation program. */
	class IlluminationPipeline
	{
	public:
		enum class Program
		{
			Indirect,
			Shadow,
			StaticGuide
		};

		/** @brief Create the state object on a native preparation worker. */
		void Create(ID3D12Device* device, ID3D12RootSignature* root, Program program);
		/** @brief Queue DXR creation once and report when the state object and identifier table are available. */
		bool Ready(const winrt::com_ptr<ID3D12Device>& device, const winrt::com_ptr<ID3D12RootSignature>& root);
		/** @brief Trace the selected program over one or more sample planes. */
		void Dispatch(ID3D12GraphicsCommandList4* commands, uint32_t width, uint32_t height, uint32_t planes = 1) const;

	private:
		struct State;
		std::shared_ptr<State> active;
	};
}
