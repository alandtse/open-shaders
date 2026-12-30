#include "IlluminationPipeline.h"

#include "DX12TaskScheduler.h"
#include "NativeResourceUpload.h"
#include "NativeShaders.h"
#include "Utils/TracyZones.h"

#include <array>
#include <atomic>
#include <cstring>
#include <directx/d3dx12.h>
#include <stdexcept>

namespace DX12Native
{
	namespace
	{
		constexpr size_t kRecordStride = D3D12_RAYTRACING_SHADER_TABLE_BYTE_ALIGNMENT;
		constexpr UINT kIdentifierBytes = D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES;
		constexpr UINT kBouncePayloadBytes = sizeof(float) * (1 + 2 + 9) + sizeof(uint32_t) * 2;
		constexpr UINT kVisibilityPayloadBytes = sizeof(float) + sizeof(uint32_t) * 2;
		constexpr UINT kPrimaryPayloadBytes = kVisibilityPayloadBytes + 3 * sizeof(uint32_t);
		constexpr UINT kTriangleAttributeBytes = sizeof(float) * 2;
		constexpr UINT kRayDepth = 1;
		enum Record : size_t
		{
			Generation,
			Miss,
			DistanceMiss,
			HitGroup,
			DistanceGroup,
			RecordCount
		};
		constexpr std::array<const wchar_t*, RecordCount> kNames{ L"IlluminationRayGen", L"IlluminationMiss", L"DistanceMiss", L"IlluminationHitGroup", L"DistanceGroup" };
	}

	struct IlluminationPipeline::State
	{
		std::atomic<bool> ready{ false };
		winrt::com_ptr<ID3D12StateObject> state;
		winrt::com_ptr<ID3D12Resource> table;

		UINT tableBytes = kIdentifierBytes;
		void Initialize(ID3D12Device* device, ID3D12RootSignature* root, Program program);
	};

	void IlluminationPipeline::State::Initialize(ID3D12Device* device, ID3D12RootSignature* root, Program program)
	{
		ZoneScopedN("DX12::Illumination::CreateDXRState");
		winrt::com_ptr<ID3D12Device5> dxr;
		DX::ThrowIfFailed(device->QueryInterface(IID_PPV_ARGS(dxr.put())));
		const auto code = Shaders::kRays.at(size_t(program)).Read();
		const D3D12_SHADER_BYTECODE bytecode{ code.data(), code.size() };
		CD3DX12_STATE_OBJECT_DESC description(D3D12_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE);
		description.CreateSubobject<CD3DX12_DXIL_LIBRARY_SUBOBJECT>()->SetDXILLibrary(&bytecode);
		auto* group = description.CreateSubobject<CD3DX12_HIT_GROUP_SUBOBJECT>();
		group->SetHitGroupExport(kNames[HitGroup]);
		group->SetHitGroupType(D3D12_HIT_GROUP_TYPE_TRIANGLES);
		const bool indirect = program == Program::Indirect;
		group->SetAnyHitShaderImport(L"IlluminationAnyHit");
		group->SetClosestHitShaderImport(L"IlluminationClosestHit");
		if (indirect) {
			auto distance = description.CreateSubobject<CD3DX12_HIT_GROUP_SUBOBJECT>();
			distance->SetHitGroupExport(kNames[DistanceGroup]);
			distance->SetHitGroupType(D3D12_HIT_GROUP_TYPE_TRIANGLES);
			distance->SetAnyHitShaderImport(L"DistanceAnyHit");
			distance->SetClosestHitShaderImport(L"DistanceClosestHit");
			tableBytes = 2 * kRecordStride;
		}
		description.CreateSubobject<CD3DX12_GLOBAL_ROOT_SIGNATURE_SUBOBJECT>()->SetRootSignature(root);
		description.CreateSubobject<CD3DX12_RAYTRACING_SHADER_CONFIG_SUBOBJECT>()->Config(indirect ? kBouncePayloadBytes : (program == Program::Shadow ? kPrimaryPayloadBytes : kVisibilityPayloadBytes), kTriangleAttributeBytes);
		description.CreateSubobject<CD3DX12_RAYTRACING_PIPELINE_CONFIG_SUBOBJECT>()->Config(kRayDepth);
		DX::ThrowIfFailed(dxr->CreateStateObject(description, IID_PPV_ARGS(state.put())));
		state->SetName(L"RaytracedIllumination::Pipeline");

		winrt::com_ptr<ID3D12StateObjectProperties> properties;
		DX::ThrowIfFailed(state->QueryInterface(IID_PPV_ARGS(properties.put())));
		std::array<std::byte, RecordCount * kRecordStride> records{};
		for (size_t i = 0; i < kNames.size(); ++i) {
			if (!indirect && (i == DistanceMiss || i == DistanceGroup))
				continue;
			const auto* identifier = properties->GetShaderIdentifier(kNames[i]);
			if (!identifier)
				throw std::runtime_error("Missing illumination shader identifier");
			std::memcpy(records.data() + i * kRecordStride, identifier, kIdentifierBytes);
		}
		table = Util::CreateNativeResource(device, D3D12_HEAP_TYPE_UPLOAD, CD3DX12_RESOURCE_DESC::Buffer(records.size()),
			D3D12_RESOURCE_STATE_GENERIC_READ, L"RaytracedIllumination::ShaderTable");
		Util::WriteNativeUpload(table.get(), records.data(), records.size());
		ready.store(true, std::memory_order_release);
	}

	void IlluminationPipeline::Create(ID3D12Device* device, ID3D12RootSignature* root, Program program)
	{
		auto created = std::make_shared<State>();
		created->Initialize(device, root, program);
		active = std::move(created);
	}

	bool IlluminationPipeline::Ready(const winrt::com_ptr<ID3D12Device>& device, const winrt::com_ptr<ID3D12RootSignature>& root)
	{
		if (!active) {
			const auto scheduler = DX12::GetTaskScheduler();
			if (!scheduler)
				return false;
			auto pending = std::make_shared<State>();
			const auto create = [weak = std::weak_ptr(pending), device, root] {
				auto pipeline = weak.lock();
				if (!pipeline)
					return;
				try {
					pipeline->Initialize(device.get(), root.get(), Program::Indirect);
				} catch (const std::exception& error) {
					logger::error("[Raytraced Illumination] DXR pipeline unavailable: {}. Retaining raster lighting until reset.", error.what());
				} catch (...) {
					logger::error("[Raytraced Illumination] DXR pipeline unavailable. Retaining raster lighting until reset.");
				}
			};
			if (!scheduler->TrySubmit(DX12::TaskLane::RuntimeGeometry, create))
				return false;
			active = std::move(pending);
		}
		return active->ready.load(std::memory_order_acquire);
	}

	void IlluminationPipeline::Dispatch(ID3D12GraphicsCommandList4* commands, uint32_t width, uint32_t height, uint32_t planes) const
	{
		ZoneScopedN("DX12::Illumination::DispatchRays");
		const auto address = active->table->GetGPUVirtualAddress();
		D3D12_DISPATCH_RAYS_DESC rays{};
		rays.RayGenerationShaderRecord = { address + Generation * kRecordStride, kIdentifierBytes };
		rays.MissShaderTable = { address + Miss * kRecordStride, active->tableBytes, active->tableBytes == kIdentifierBytes ? kIdentifierBytes : kRecordStride };
		rays.HitGroupTable = { address + HitGroup * kRecordStride, active->tableBytes, active->tableBytes == kIdentifierBytes ? kIdentifierBytes : kRecordStride };
		rays.Width = width;
		rays.Height = height;
		rays.Depth = planes;
		commands->SetPipelineState1(active->state.get());
		commands->DispatchRays(&rays);
	}
}
