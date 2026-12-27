#include "IlluminationFilter.h"

#include "Utils/FileSystem.h"
#include "VideoMemoryBudget.h"

#include <directx/d3dx12.h>

namespace DX12Native
{
	void IlluminationFilter::Load(ID3D12Device* device, UINT srvs, UINT uavs, UINT words, const char* program, const wchar_t* name)
	{
		CD3DX12_DESCRIPTOR_RANGE ranges[2]{};
		ranges[0].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, srvs, 0);
		ranges[1].Init(D3D12_DESCRIPTOR_RANGE_TYPE_UAV, uavs, 0);
		CD3DX12_ROOT_PARAMETER params[2]{};
		params[0].InitAsDescriptorTable(UINT(std::size(ranges)), ranges);
		params[1].InitAsConstants(words, 0);
		const CD3DX12_ROOT_SIGNATURE_DESC signature(UINT(std::size(params)), params);
		winrt::com_ptr<ID3DBlob> serialized, errors;
		DX::ThrowIfFailed(D3D12SerializeRootSignature(&signature, D3D_ROOT_SIGNATURE_VERSION_1, serialized.put(), errors.put()));
		DX::ThrowIfFailed(device->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(), IID_PPV_ARGS(root.put())));
		root->SetName(name);

		constexpr uint64_t kMaxProgramBytes = 4 * VideoMemoryBudget::kMiB;
		const auto code = Util::FileHelpers::ReadBoundedBinary(Util::PathHelpers::GetShadersPath() / "DX12NativeScene" / program, kMaxProgramBytes);
		D3D12_COMPUTE_PIPELINE_STATE_DESC description{};
		description.pRootSignature = root.get();
		description.CS = { code.data(), code.size() };
		DX::ThrowIfFailed(device->CreateComputePipelineState(&description, IID_PPV_ARGS(pipeline.put())));
		pipeline->SetName(name);
	}
}
