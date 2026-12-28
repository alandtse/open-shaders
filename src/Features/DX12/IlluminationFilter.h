#pragma once

#include <cstdint>
#include <d3d12.h>
#include <memory>
#include <winrt/base.h>

namespace DX12Native
{
	/** @brief Signals/checker bits: 1 GI, 2 unified reflections. Trace when (x+y+frame) is even. */
	struct IlluminationFilterInputs
	{
		ID3D12Resource* receivers;           // Seven layers, NON_PIXEL_SHADER_RESOURCE.
		ID3D12Resource *diffuse, *specular;  // UAV, with receiver class and coverage in alpha.
		ID3D12Resource* distances;           // UAV with signed GI/reflection ray lengths in xy. A miss is -1.
		uint32_t frame, scope, signals, checker;
		bool reset, waterReflections;
	};

	/** @brief Shared descriptor layout and shader loader for the two reconstruction passes. */
	struct IlluminationFilter
	{
		winrt::com_ptr<ID3D12RootSignature> root;
		winrt::com_ptr<ID3D12PipelineState> pipeline;

		void Load(ID3D12Device* device, UINT srvs, UINT uavs, UINT words, const char* program, const wchar_t* name);
	};
}
