#include "DX12NativeShadowTrace.h"
#include "DX12NativeCharacterCasters.h"
#include "DX12GpuRetirement.h"
#include "../NativeLLF/NativeLLF.h"
#include "Utils/D3D.h"
#include "Utils/FileSystem.h"
#include "Utils/TracyZones.h"
#include "VideoMemoryBudget.h"

#include <algorithm>
#include <cstring>
#include <directx/d3dx12.h>
#include <stdexcept>
#include <tuple>

namespace DX12Native
{
	namespace
	{
		constexpr UINT kLayers = 1, kDescriptors = 23;
		struct Camera { Matrix inverseProjection, inverseView; float4 positionAdjust; };
		struct Constants
		{
			Camera camera;
			uint32_t width, height, frame, lights;
			uint32_t preparedNodes, dynamicNodes, dynamicEnabled, firstPerson;
			uint32_t samples; float reach, nearExclusion, emitterScale;
			float primaryNear, primaryFar, receiverBias, emitterBias;
			uint32_t rooms, padding[3];
		};
		static_assert(sizeof(Camera) == 144 && sizeof(Constants) == 224);
		struct Reconstruction { uint32_t width, height; float absoluteTolerance, relativeTolerance; };
		constexpr UINT kReconstructionOffset = 512;

		winrt::com_ptr<ID3D12Resource> Upload(ID3D12Device* device, uint64_t bytes, const void* data = nullptr)
		{
			const auto heap = CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_UPLOAD);
			const auto desc = CD3DX12_RESOURCE_DESC::Buffer(bytes);
			winrt::com_ptr<ID3D12Resource> buffer;
			DX::ThrowIfFailed(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
				D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(buffer.put())));
			if (data) {
				void* mapped = nullptr;
				const D3D12_RANGE noRead{};
				DX::ThrowIfFailed(buffer->Map(0, &noRead, &mapped));
				std::memcpy(mapped, data, size_t(bytes));
				buffer->Unmap(0, nullptr);
			}
			return buffer;
		}
		template <class T>
		winrt::com_ptr<ID3D12Resource> UploadVector(ID3D12Device* device, const std::vector<T>& data)
		{
			const T empty{};
			return data.empty() ? Upload(device, sizeof(T), &empty) :
				Upload(device, uint64_t(data.size()) * sizeof(T), data.data());
		}
		struct LightResources
		{
			std::shared_ptr<const NativeLLF::Frame> inventory;
			std::shared_ptr<const LightHierarchy::Subtree> prepared, dynamic;
			winrt::com_ptr<ID3D12Resource> emitters, preparedNodes, dynamicNodes, flags, rooms;
		};
		D3D12_CPU_DESCRIPTOR_HANDLE Cpu(const ShadowMaskFrame& f, UINT step, UINT index)
		{
			auto handle = f.descriptors->GetCPUDescriptorHandleForHeapStart();
			handle.ptr += SIZE_T(step) * index;
			return handle;
		}
		D3D12_GPU_DESCRIPTOR_HANDLE Gpu(const ShadowMaskFrame& f, UINT step, UINT index)
		{
			auto handle = f.descriptors->GetGPUDescriptorHandleForHeapStart();
			handle.ptr += UINT64(step) * index;
			return handle;
		}
		void BufferSrv(ID3D12Device* device, ID3D12Resource* resource, UINT count, UINT stride, D3D12_CPU_DESCRIPTOR_HANDLE cpu)
		{
			D3D12_SHADER_RESOURCE_VIEW_DESC desc{};
			desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			desc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
			desc.Buffer.NumElements = std::max(count, 1u);
			desc.Buffer.StructureByteStride = stride;
			device->CreateShaderResourceView(resource, &desc, cpu);
		}
		void TextureSrv(ID3D12Device* device, ID3D12Resource* resource, D3D12_CPU_DESCRIPTOR_HANDLE cpu)
		{
			D3D12_SHADER_RESOURCE_VIEW_DESC desc{};
			desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			desc.Format = resource->GetDesc().Format;
			desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
			desc.Texture2D.MipLevels = 1;
			device->CreateShaderResourceView(resource, &desc, cpu);
		}
		void TextureUav(ID3D12Device* device, ID3D12Resource* resource, D3D12_CPU_DESCRIPTOR_HANDLE cpu)
		{
			D3D12_UNORDERED_ACCESS_VIEW_DESC desc{};
			desc.Format = resource->GetDesc().Format;
			desc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
			device->CreateUnorderedAccessView(resource, nullptr, &desc, cpu);
		}
		void Transition(ID3D12GraphicsCommandList* cmd, ID3D12Resource* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
		{
			const auto barrier = CD3DX12_RESOURCE_BARRIER::Transition(resource, before, after);
			cmd->ResourceBarrier(1, &barrier);
		}
	}

	struct ShadowMaskTrace::State
	{
		std::atomic<Outcome> outcome{ Outcome::None };
		std::atomic<uint32_t> lightCount{ 0 }, sampleCount{ 0 };
		std::atomic<std::shared_ptr<const ShadowMaskFrame>> published;
		GraphicsBackend backend;
		SharedFence ready;
		winrt::com_ptr<ID3D12RootSignature> traceRoot, reconstructionRoot;
		winrt::com_ptr<ID3D12PipelineState> tracePipeline, reconstructionPipeline;
		std::array<std::shared_ptr<ShadowMaskFrame>, 4> slots;
		std::shared_ptr<const LightResources> lights;
		VideoMemoryBudget budget;

		~State()
		{
			published.store(nullptr);
			for (auto& slot : slots) {
				if (!slot || GpuFenceRetired(slot->readyFence.get(), slot->readyValue))
					continue;
				auto dependency = FencePoint(slot->readyFence.get(), slot->readyValue);
				RetireAfterFences(std::tuple{ traceRoot, tracePipeline, reconstructionRoot, reconstructionPipeline, std::move(slot) },
					backend.d3d12Device, { std::move(dependency) });
			}
		}

		void Initialize(const GraphicsBackend& requested)
		{
			if (tracePipeline && reconstructionPipeline && ready.fence11) {
				if (backend.d3d12Device.get() != requested.d3d12Device.get() || backend.commandQueue.get() != requested.commandQueue.get())
					throw std::runtime_error("Sampled shadow device changed");
				return;
			}
			backend = requested;
			auto* device = backend.d3d12Device.get();
			if (!device || !backend.commandQueue)
				throw std::runtime_error("Native shadow backend unavailable");
			D3D12_DESCRIPTOR_RANGE traceSrvs[] = {
				{ D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 2, 0, 0 },
				{ D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 15, 4, 0, 1 }
			};
			D3D12_DESCRIPTOR_RANGE traceUavs{ D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 3, 0, 0, 0 };
			D3D12_DESCRIPTOR_RANGE reconstructSrvs{ D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 3, 0, 0, 0 };
			D3D12_DESCRIPTOR_RANGE reconstructUavs{ D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 0 };
			CD3DX12_ROOT_PARAMETER trace[5];
			trace[0].InitAsShaderResourceView(0);
			trace[1].InitAsShaderResourceView(3);
			trace[2].InitAsDescriptorTable(2, traceSrvs);
			trace[3].InitAsDescriptorTable(1, &traceUavs);
			trace[4].InitAsConstantBufferView(0);
			CD3DX12_ROOT_PARAMETER reconstruct[3];
			reconstruct[0].InitAsDescriptorTable(1, &reconstructSrvs);
			reconstruct[1].InitAsDescriptorTable(1, &reconstructUavs);
			reconstruct[2].InitAsConstantBufferView(0);
			const auto create = [&](const auto& parameters, const char* filename, auto& root, auto& pipeline) {
				const CD3DX12_ROOT_SIGNATURE_DESC signature(UINT(std::size(parameters)), parameters);
				winrt::com_ptr<ID3DBlob> serialized, errors;
				DX::ThrowIfFailed(D3D12SerializeRootSignature(&signature, D3D_ROOT_SIGNATURE_VERSION_1, serialized.put(), errors.put()));
				winrt::com_ptr<ID3D12RootSignature> newRoot;
				DX::ThrowIfFailed(device->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(), IID_PPV_ARGS(newRoot.put())));
				const auto shader = Util::FileHelpers::ReadBoundedBinary(Util::PathHelpers::GetShadersPath() / "DX12NativeScene" / filename, 16 * VideoMemoryBudget::kMiB);
				D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
				desc.pRootSignature = newRoot.get();
				desc.CS = { shader.data(), shader.size() };
				winrt::com_ptr<ID3D12PipelineState> newPipeline;
				DX::ThrowIfFailed(device->CreateComputePipelineState(&desc, IID_PPV_ARGS(newPipeline.put())));
				root = std::move(newRoot);
				pipeline = std::move(newPipeline);
			};
			create(trace, "TraceNativeShadowMask.dxil", traceRoot, tracePipeline);
			create(reconstruct, "ReconstructNativeShadowMask.dxil", reconstructionRoot, reconstructionPipeline);
			ready.Create(device, backend.d3d11Device.get(), "DX12NativeScene::SampledShadowReady");
		}

		std::shared_ptr<const LightResources> PrepareLights(const std::shared_ptr<const NativeLLF::Frame>& inventory)
		{
			if (lights && lights->inventory->revision == inventory->revision && lights->inventory->scope == inventory->scope)
				return lights;
			auto result = std::make_shared<LightResources>();
			auto* device = backend.d3d12Device.get();
			result->inventory = inventory;
			result->prepared = inventory->shadowHierarchy->prepared;
			result->dynamic = inventory->shadowHierarchy->dynamic;
			result->emitters = UploadVector(device, inventory->packedEmitters);
			result->flags = UploadVector(device, inventory->shadowRoomFlags);
			result->rooms = UploadVector(device, inventory->shadowRoomIdentities);
			result->preparedNodes = lights && lights->prepared == result->prepared ? lights->preparedNodes : UploadVector(device, result->prepared->nodes);
			result->dynamicNodes = lights && lights->dynamic == result->dynamic ? lights->dynamicNodes : UploadVector(device, result->dynamic->nodes);
			lights = result;
			return result;
		}

		std::shared_ptr<ShadowMaskFrame> Allocate(UINT width, UINT height)
		{
			auto* device = backend.d3d12Device.get();
			auto frame = std::make_shared<ShadowMaskFrame>();
			frame->width = width;
			frame->height = height;
			constexpr auto flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
			const auto localDesc = [&](DXGI_FORMAT format) { return CD3DX12_RESOURCE_DESC::Tex2D(format, width, height, kLayers, 1, 1, 0, flags); };
			const auto sharedDesc = [&](DXGI_FORMAT format) { return CD3DX12_RESOURCE_DESC::Tex2D(format, width, height, kLayers, 1, 1, 0, flags | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS); };
			const auto add = [&](const D3D12_RESOURCE_DESC& desc) {
				D3D12_FEATURE_DATA_FORMAT_SUPPORT support{ desc.Format };
				DX::ThrowIfFailed(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support)));
				if (!(support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE) || !(support.Support1 & D3D12_FORMAT_SUPPORT1_SHADER_LOAD))
					throw std::runtime_error("Sampled shadow format unsupported");
				const auto bytes = device->GetResourceAllocationInfo(0, 1, &desc).SizeInBytes;
				if (!bytes || bytes == UINT64_MAX || frame->allocationBytes > UINT64_MAX - bytes)
					throw std::runtime_error("Sampled shadow allocation invalid");
				frame->allocationBytes += bytes;
			};
			add(localDesc(DXGI_FORMAT_R16G16_FLOAT));
			add(localDesc(DXGI_FORMAT_R32G32_UINT));
			add(sharedDesc(DXGI_FORMAT_R16G16_FLOAT));
			add(sharedDesc(DXGI_FORMAT_R32_FLOAT));
			uint64_t tracked = 0;
			for (const auto& slot : slots)
				if (slot)
					tracked += slot->allocationBytes;
			const auto allowance = budget.Query(device, tracked).effectiveBytes;
			if (tracked > allowance || frame->allocationBytes > allowance - tracked)
				throw std::runtime_error("Sampled shadow allocation exceeds DXGI budget");
			const auto local = [&](DXGI_FORMAT format) {
				const auto heap = CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_DEFAULT);
				const auto desc = localDesc(format);
				winrt::com_ptr<ID3D12Resource> resource;
				DX::ThrowIfFailed(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
					D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(resource.put())));
				return resource;
			};
			const auto shared = [&](DXGI_FORMAT format, const char* name) {
				D3D11_TEXTURE2D_DESC desc{};
				desc.Width = width; desc.Height = height; desc.MipLevels = 1; desc.ArraySize = kLayers;
				desc.Format = format; desc.SampleDesc.Count = 1; desc.Usage = D3D11_USAGE_DEFAULT;
				desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
				return std::make_unique<WrappedResource>(desc, backend.d3d11Device.get(), device, name);
			};
			frame->rawMask = local(DXGI_FORMAT_R16G16_FLOAT);
			frame->identity = local(DXGI_FORMAT_R32G32_UINT);
			frame->mask = shared(DXGI_FORMAT_R16G16_FLOAT, "DX12NativeScene::CombinedShadow");
			frame->distance = shared(DXGI_FORMAT_R32_FLOAT, "DX12NativeScene::ReceiverDistance");
			frame->constants = Upload(device, 768);
			D3D12_DESCRIPTOR_HEAP_DESC desc{};
			desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
			desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
			desc.NumDescriptors = kDescriptors;
			DX::ThrowIfFailed(device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(frame->descriptors.put())));
			DX::ThrowIfFailed(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(frame->allocator.put())));
			DX::ThrowIfFailed(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, frame->allocator.get(), nullptr, IID_PPV_ARGS(frame->commands.put())));
			DX::ThrowIfFailed(frame->commands->Close());

			return frame;
		}

		static bool Reusable(const std::shared_ptr<ShadowMaskFrame>& slot)
		{
			return slot && slot.use_count() == 1 && GpuFenceRetired(slot->readyFence.get(), slot->readyValue);
		}

		bool Dispatch(const std::shared_ptr<ShadowMaskFrame>& attempted, const ShadowTraceControls& controls,
			const std::function<std::shared_ptr<const CharacterCasterFrame>()>& resolveCharacters)
		{
			ZoneScopedN("NativeShadow::Dispatch");
			bool submitted = false, recording = false;
			try {
				auto& f = *attempted;
				const auto& scene = f.scene;
				const auto& inventory = f.inventory;
				const auto frameNumber = f.frame;
				const auto characters = resolveCharacters ? resolveCharacters() : nullptr;
				f.characters = characters && characters->Submitted(frameNumber, scene->scope) ? characters : nullptr;
				auto packed = PrepareLights(inventory);
				f.lightResources = packed;
				const auto camera = [](const globals::FrameBuffer& view) { return Camera{ view.CameraProjInverse, view.CameraViewInverse, view.CameraPosAdjust }; };
				const auto samples = std::clamp(controls.samples, 1u, SampledShadow::kSampledShadowMaxSamples);
				Constants constants{ camera(controls.camera),
					f.width, f.height, frameNumber, uint32_t(inventory->packedEmitters.size()),
					uint32_t(packed->prepared->nodes.size()), uint32_t(packed->dynamic->nodes.size()), f.characters ? 1u : 0u,
					controls.firstPerson ? 1u : 0u, samples, controls.reach, controls.nearExclusionRadius, 1.0f,
					controls.primaryNear, controls.primaryFar, 0.1f, 0.1f, uint32_t(inventory->shadowRoomIdentities.size()), {} };
				const Reconstruction reconstruction{ f.width, f.height, 1.0f, 0.002f };
				void* mapped = nullptr;
				const D3D12_RANGE noRead{};
				DX::ThrowIfFailed(f.constants->Map(0, &noRead, &mapped));
				std::memcpy(mapped, &constants, sizeof(constants));
				std::memcpy(static_cast<std::byte*>(mapped) + kReconstructionOffset, &reconstruction, sizeof(reconstruction));
				f.constants->Unmap(0, nullptr);

				auto* device = backend.d3d12Device.get();
				const UINT step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
				BufferSrv(device, packed->emitters.get(), constants.lights * 4, 16, Cpu(f, step, 0));
				scene->receiverGeometry.Bind(device, Cpu(f, step, 1), step);
				BufferSrv(device, packed->preparedNodes.get(), constants.preparedNodes, sizeof(LightHierarchy::Node), Cpu(f, step, 6));
				BufferSrv(device, packed->dynamicNodes.get(), constants.dynamicNodes, sizeof(LightHierarchy::Node), Cpu(f, step, 7));
				const auto& dynamicGeometry = f.characters ? f.characters->receiverGeometry : scene->receiverGeometry;
				dynamicGeometry.Bind(device, Cpu(f, step, 8), step);
				const auto* actors = f.characters ? (f.characters->actorSource ? f.characters->actorSource.get() : f.characters.get()) : nullptr;
				auto* positions = actors && actors->positions ? actors->positions.get() : scene->receiverGeometry.resources[1].get();
				BufferSrv(device, positions, UINT(positions->GetDesc().Width / 12), 12, Cpu(f, step, 13));
				BufferSrv(device, packed->flags.get(), constants.lights, 16, Cpu(f, step, 14));
				BufferSrv(device, packed->rooms.get(), constants.rooms, 16, Cpu(f, step, 15));
				auto* traceOutput = controls.reconstruct ? f.rawMask.get() : f.mask->resource.get();
				TextureUav(device, traceOutput, Cpu(f, step, 16));
				TextureUav(device, f.distance->resource.get(), Cpu(f, step, 17));
				TextureUav(device, f.identity.get(), Cpu(f, step, 18));
				TextureSrv(device, f.rawMask.get(), Cpu(f, step, 19));
				TextureSrv(device, f.distance->resource.get(), Cpu(f, step, 20));
				TextureSrv(device, f.identity.get(), Cpu(f, step, 21));
				TextureUav(device, f.mask->resource.get(), Cpu(f, step, 22));

				DX::ThrowIfFailed(f.allocator->Reset());
				DX::ThrowIfFailed(f.commands->Reset(f.allocator.get(), tracePipeline.get()));
				recording = true;
				auto* cmd = f.commands.get();
				ID3D12DescriptorHeap* heaps[]{ f.descriptors.get() };
				cmd->SetDescriptorHeaps(1, heaps);
				cmd->SetComputeRootSignature(traceRoot.get());
				cmd->SetComputeRootShaderResourceView(0, scene->acceleration->GetGPUVirtualAddress());
				cmd->SetComputeRootShaderResourceView(1, (f.characters ? f.characters->acceleration : scene->acceleration)->GetGPUVirtualAddress());
				cmd->SetComputeRootDescriptorTable(2, Gpu(f, step, 0));
				cmd->SetComputeRootDescriptorTable(3, Gpu(f, step, 16));
				cmd->SetComputeRootConstantBufferView(4, f.constants->GetGPUVirtualAddress());
				for (auto* resource : { traceOutput, f.distance->resource.get(), f.identity.get() })
					Transition(cmd, resource, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
				cmd->Dispatch((f.width + 7) / 8, (f.height + 7) / 8, 1);
				if (controls.reconstruct) {
					Transition(cmd, f.mask->resource.get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
					for (auto* resource : { traceOutput, f.distance->resource.get(), f.identity.get() })
						Transition(cmd, resource, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					cmd->SetPipelineState(reconstructionPipeline.get());
					cmd->SetComputeRootSignature(reconstructionRoot.get());
					cmd->SetComputeRootDescriptorTable(0, Gpu(f, step, 19));
					cmd->SetComputeRootDescriptorTable(1, Gpu(f, step, 22));
					cmd->SetComputeRootConstantBufferView(2, f.constants->GetGPUVirtualAddress() + kReconstructionOffset);
					cmd->Dispatch((f.width + 7) / 8, (f.height + 7) / 8, 1);
					for (auto* resource : { traceOutput, f.distance->resource.get(), f.identity.get() })
						Transition(cmd, resource, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
					Transition(cmd, f.mask->resource.get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
				} else {
					for (auto* resource : { traceOutput, f.distance->resource.get(), f.identity.get() })
						Transition(cmd, resource, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
				}
				DX::ThrowIfFailed(cmd->Close());
				recording = false;

				DX::ThrowIfFailed(backend.commandQueue->Wait(scene->producerFence.get(), scene->producerValue));
				if (f.characters)
					DX::ThrowIfFailed(backend.commandQueue->Wait(f.characters->readyFence.get(), f.characters->readyValue));
				ID3D12CommandList* lists[]{ cmd };
				backend.commandQueue->ExecuteCommandLists(1, lists);
				submitted = true;
				DX::ThrowIfFailed(backend.commandQueue->Signal(f.readyFence.get(), f.readyValue));
				lightCount.store(constants.lights);
				sampleCount.store(samples);
				outcome.store(Outcome::Dispatched);
				return true;
			} catch (...) {
				if (recording)
					(void)attempted->commands->Close();
				// Nothing was exposed to DX11. Retain submitted GPU work until
				// a recovery fence retires; discard unsubmitted failed allocators.
				if (submitted) {
					const auto rescue = ready.Next();
					attempted->readyValue = SUCCEEDED(backend.commandQueue->Signal(ready.fence12.get(), rescue)) ? rescue : UINT64_MAX;
				} else {
					attempted->readyValue = 0;
					for (auto& slot : slots)
						if (slot == attempted)
							slot.reset();
				}
				outcome.store(Outcome::Failed);
				logger::warn("[DX12NativeScene] Sampled shadow dispatch failed: {}", Util::DescribeCurrentD3DException());
				return false;
			}
		}
	};

	ShadowMaskTrace::ShadowMaskTrace() : state(std::make_shared<State>()) {}
	ShadowMaskTrace::~ShadowMaskTrace() = default;
	void ShadowMaskTrace::Reset()
	{
		state = std::make_shared<State>();
	}
	void ShadowMaskTrace::ReportSkipped(Outcome outcome) { state->outcome.store(outcome); }
	ShadowMaskTrace::Outcome ShadowMaskTrace::LastOutcome() const { return state->outcome.load(); }
	uint32_t ShadowMaskTrace::LastLightCount() const { return state->lightCount.load(); }
	uint32_t ShadowMaskTrace::LastSampleCount() const { return state->sampleCount.load(); }
	std::shared_ptr<const ShadowMaskFrame> ShadowMaskTrace::Get(uint32_t frame) const
	{
		auto result = state->published.load(std::memory_order_acquire);
		return result && result->frame == frame ? result : nullptr;
	}
	bool ShadowMaskTrace::Request(const GraphicsBackend& backend, std::shared_ptr<const TopLevel> scene,
		std::shared_ptr<const NativeLLF::Frame> inventory, uint32_t frame, ShadowTraceControls controls,
		std::function<std::shared_ptr<const CharacterCasterFrame>()> resolveCharacters)
	{
		if (!scene || !scene->acceleration || !scene->producerFence || !scene->receiverGeometry.resources[0])
			{ ReportSkipped(Outcome::NoScene); return false; }
		if (!inventory || !inventory->shadowHierarchy || !inventory->shadowHierarchy->prepared || !inventory->shadowHierarchy->dynamic ||
			inventory->scope != scene->scope || inventory->packedEmitters.empty() ||
			inventory->packedEmitters.size() != inventory->shadowRoomFlags.size())
			{ ReportSkipped(Outcome::NoLights); return false; }
		if (!controls.viewportWidth || !controls.viewportHeight)
			{ ReportSkipped(Outcome::NoCamera); return false; }
		auto job = state;
		if (Get(frame))
			return true;
		// The engine render hook owns the complete record/submit/publication
		// sequence. No worker mailbox or promise fence can race consumption.
		job->published.store(nullptr, std::memory_order_release);
		try {
			job->Initialize(backend);
			for (auto& slot : job->slots) {
				if (!slot || !GpuFenceRetired(slot->readyFence.get(), slot->readyValue))
					continue;
				// GPU inputs are no longer in use once the producer completes.
				// DX11 only retains the output and immutable frame identity.
				slot->characters.reset();
				slot->lightResources.reset();
				if (State::Reusable(slot) && (slot->width != controls.viewportWidth || slot->height != controls.viewportHeight))
					slot.reset();
			}
			auto it = std::ranges::find_if(job->slots, [&](const auto& slot) {
				return State::Reusable(slot) && slot->width == controls.viewportWidth && slot->height == controls.viewportHeight;
			});
			if (it == job->slots.end()) {
				it = std::ranges::find_if(job->slots, [](const auto& slot) { return !slot; });
				if (it == job->slots.end()) {
					ReportSkipped(Outcome::NoFreeSlot);
					return false;
				}
				*it = job->Allocate(controls.viewportWidth, controls.viewportHeight);
			}
			auto output = *it;
			output->scene = std::move(scene);
			output->inventory = std::move(inventory);
			output->frame = frame;
			output->readyFence = job->ready.fence12;
			output->sharedReady = job->ready.fence11;
			output->debugLights.clear();
			output->debugPreparedCount = 0;
			if (controls.captureDebugLights) {
				output->debugLights = output->inventory->nativeLights;
				output->debugPreparedCount = output->inventory->preparedCount;
			}
			output->readyValue = output->sharedValue = job->ready.Next();
			if (!job->Dispatch(output, controls, resolveCharacters))
				return false;
			// Publish only after ExecuteCommandLists and Signal both succeeded.
			job->published.store(output, std::memory_order_release);
			return true;
		} catch (...) {
			job->outcome.store(Outcome::Failed);
			logger::warn("[DX12NativeScene] Synchronous shadow preparation failed: {}", Util::DescribeCurrentD3DException());
			return false;
		}
	}
}
