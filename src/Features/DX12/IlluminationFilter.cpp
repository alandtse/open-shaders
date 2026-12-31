#include "IlluminationFilter.h"

#include "Globals.h"
#include "NativeResourceUpload.h"
#include "NativeShaders.h"
#include "TilePreparationPolicy.h"
#include "Utils/D3D.h"
#include "Utils/PerfUtils.h"

#include <directx/d3dx12.h>

namespace DX12Native
{
	std::pair<float, float> IlluminationFilterInputs::Jitter() const
	{
		if (!camera)
			return {};
		return { camera->CameraProj.m[0][2] - camera->CameraProjUnjittered.m[0][2],
			camera->CameraProj.m[1][2] - camera->CameraProjUnjittered.m[1][2] };
	}

	bool FilterRetry::Blocked(Variant requested)
	{
		if (!failed.signals)
			return false;
		if (requested != failed) {
			*this = {};
			return false;
		}
		return !memoryFailures || Util::QpcDeadlinePending(Util::GetQpcTicks(), retryAfter);
	}

	void FilterRetry::Fail(Variant requested, const char* fallback) noexcept
	{
		failed = requested;
		if (Util::CaughtOutOfMemory()) {
			retryAfter = Util::QpcDeadlineAfterMs(Util::GetQpcTicks(), Util::GetQpcFrequency(),
				DX12::ConsolidationRetryDelayMs(++memoryFailures));
			if (memoryFailures > 1)
				return;
		} else {
			memoryFailures = 0;
		}
		try {
			logger::warn("[Raytraced Illumination] {} ({})", fallback, Util::DescribeCurrentD3DException());
		} catch (...) {}
	}

	void IlluminationFilter::Load(ID3D12Device* device, UINT srvs, UINT uavs, UINT words, const Shaders::Bytecode& program, const wchar_t* name)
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

		const auto code = program.Read();
		D3D12_COMPUTE_PIPELINE_STATE_DESC description{};
		description.pRootSignature = root.get();
		description.CS = { code.data(), code.size() };
		DX::ThrowIfFailed(device->CreateComputePipelineState(&description, IID_PPV_ARGS(pipeline.put())));
		pipeline->SetName(name);
	}
}
