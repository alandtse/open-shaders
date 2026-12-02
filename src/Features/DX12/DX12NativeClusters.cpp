#include "DX12NativeClusters.h"

#include "../../../package/Shaders/Common/NativeClusterLayout.hlsli"
#include "../NativeLLF/NativeLLF.h"
#include "DX12GpuRetirement.h"
#include "GraphicsBackend.h"
#include "GraphicsInterop.h"
#include "Globals.h"
#include "NativeWorldClusterPolicy.h"
#include "DX12TaskScheduler.h"
#include "Utils/D3D.h"
#include "Utils/FileSystem.h"
#include "Utils/TracyZones.h"
#include "VideoMemoryBudget.h"

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <directx/d3dx12.h>
#include <stdexcept>
#include <tuple>
#include <utility>
#include <vector>

namespace DX12Native
{
	namespace
	{
		struct Constants
		{
			float4 origin, extent;
			uint32_t size[3], lightCount;
			uint32_t firstCluster, clusterCount;
		};
		constexpr uint64_t kSphereOffset = D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT;
		static_assert(offsetof(Constants, size) == 32);
		static_assert(offsetof(Constants, firstCluster) == 48);
		static_assert(sizeof(Constants) <= kSphereOffset);
		static_assert(ClusteredLighting::kMaxLights == kClusterLightLimit);
		static_assert(WorldClusters::kThreadGroupSize == kClusterThreads);

		WorldClusters::Sphere SphereAt(const NativeLLF::Frame& inventory, size_t i)
		{
			const auto& p = inventory.sources[i].light.position;
			return { { p.x, p.y, p.z }, inventory.raster[i].radius };
		}
	}

	struct NativeClusters::Slot
	{
		std::unique_ptr<WrappedResource> texture;
		winrt::com_ptr<ID3D12Resource> upload;
		winrt::com_ptr<ID3D12DescriptorHeap> descriptors;
		winrt::com_ptr<ID3D12CommandAllocator> allocator;
		winrt::com_ptr<ID3D12GraphicsCommandList> commands;
		WorldClusters::Grid grid;
		std::vector<WorldClusters::Sphere> envelopes;
		uintptr_t sceneIdentity = 0;
		uint32_t cell = 0, height = 0, nextCluster = 0;
		uint64_t allocationBytes = 0, produced = 0;
		std::atomic<uint64_t> read{ 0 };
	};

	struct NativeClusters::State
	{
		std::shared_ptr<DX12::TaskScheduler> scheduler;
		winrt::com_ptr<ID3D11Device> device;
		winrt::com_ptr<ID3D11DeviceContext> context;
		GraphicsBackend backend;
		SharedFence ready, consumed;
		winrt::com_ptr<ID3D12RootSignature> root;
		winrt::com_ptr<ID3D12PipelineState> pipeline;
		std::array<std::shared_ptr<Slot>, 3> slots;
		std::shared_ptr<Slot> building;
		std::atomic<std::shared_ptr<Slot>> submitted{};
		std::atomic<bool> scheduled{ false }, inProgress{ false }, closing{ false };
		std::atomic<uint64_t> publications{}, busy{}, budgetDenied{}, invalidInputs{}, dispatchFailures{}, deviceRemovals{}, reusedFrames{}, unculledFrames{}, steps{};
		bool failureLogged = false;

		~State()
		{
			// A reset invalidates publication immediately. The task retains this
			// state and submitted GPU objects retire without blocking the caller.
			for (auto& slot : slots) {
				if (!slot)
					continue;
				std::vector dependencies{ FencePoint(ready.fence12.get(), slot->produced), FencePoint(consumed.fence12.get(), slot->read.load(std::memory_order_acquire)) };
				RetireAfterFences(std::tuple{ backend.commandQueue, root, pipeline, std::move(slot) }, backend.d3d12Device, std::move(dependencies));
			}
		}

		void Initialize()
		{
			std::string reason;
			const auto requested = GraphicsBackend::Create(device.get(), context.get(), reason);
			if (!requested)
				throw std::runtime_error(reason);
			auto* native = requested->d3d12Device.get();
			const auto shader = Util::FileHelpers::ReadBoundedBinary(
				Util::PathHelpers::GetShadersPath() / "DX12NativeScene" / "BuildLightClusters.dxil", VideoMemoryBudget::kMiB);
			const D3D12_DESCRIPTOR_RANGE range{ D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 0 };
			D3D12_ROOT_PARAMETER params[3]{};
			params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
			params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
			params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
			params[2].DescriptorTable = { 1, &range };
			const D3D12_ROOT_SIGNATURE_DESC signature{ UINT(std::size(params)), params, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE };
			winrt::com_ptr<ID3DBlob> serialized, errors;
			DX::ThrowIfFailed(D3D12SerializeRootSignature(&signature, D3D_ROOT_SIGNATURE_VERSION_1, serialized.put(), errors.put()));
			winrt::com_ptr<ID3D12RootSignature> newRoot;
			DX::ThrowIfFailed(native->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(), IID_PPV_ARGS(newRoot.put())));
			newRoot->SetName(L"NativeLLF::WorldClusterRoot");
			D3D12_COMPUTE_PIPELINE_STATE_DESC description{};
			description.pRootSignature = newRoot.get();
			description.CS = { shader.data(), shader.size() };
			winrt::com_ptr<ID3D12PipelineState> newPipeline;
			DX::ThrowIfFailed(native->CreateComputePipelineState(&description, IID_PPV_ARGS(newPipeline.put())));
			newPipeline->SetName(L"NativeLLF::WorldClusterPipeline");

			ready.Create(native, requested->d3d11Device.get(), "NativeLLF::WorldClustersReady");
			consumed.Create(native, requested->d3d11Device.get(), "NativeLLF::WorldClustersConsumed");
			backend = *requested;
			backend.commandQueue->SetName(L"NativeLLF::WorldClusterQueue");
			root = std::move(newRoot);
			pipeline = std::move(newPipeline);
		}

		std::shared_ptr<Slot> Allocate(uint32_t height)
		{
			auto* native = backend.d3d12Device.get();
			const auto texture = CD3DX12_RESOURCE_DESC::Tex2D(DXGI_FORMAT_R32_UINT, kClusterTextureWidth, height,
				1, 1, 1, 0, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
			const auto allocation = native->GetResourceAllocationInfo(0, 1, &texture).SizeInBytes;
			uint64_t tracked = 0;
			for (const auto& retained : slots)
				if (retained)
					tracked += retained->allocationBytes;
			const auto budget = VideoMemoryBudget{}.Query(native, tracked).effectiveBytes;
			if (!allocation || allocation > budget || tracked > budget - allocation) {
				budgetDenied.fetch_add(1, std::memory_order_relaxed);
				return {};
			}
			auto next = std::make_shared<Slot>();
			next->height = height;
			next->allocationBytes = allocation;
			const D3D11_TEXTURE2D_DESC desc{ kClusterTextureWidth, height, 1, 1, DXGI_FORMAT_R32_UINT,
				{ 1, 0 }, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, 0, 0 };
			next->texture = std::make_unique<WrappedResource>(desc, backend.d3d11Device.get(), native, "NativeLLF::WorldClusterWords");
			const auto heap = CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_UPLOAD);
			const auto upload = CD3DX12_RESOURCE_DESC::Buffer(kSphereOffset + uint64_t(kClusterLightLimit) * sizeof(WorldClusters::Sphere));
			DX::ThrowIfFailed(native->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &upload,
				D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(next->upload.put())));
			next->upload->SetName(L"NativeLLF::WorldClusterUpload");
			const D3D12_DESCRIPTOR_HEAP_DESC descriptors{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
			DX::ThrowIfFailed(native->CreateDescriptorHeap(&descriptors, IID_PPV_ARGS(next->descriptors.put())));
			D3D12_UNORDERED_ACCESS_VIEW_DESC view{};
			view.Format = DXGI_FORMAT_R32_UINT;
			view.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
			native->CreateUnorderedAccessView(next->texture->resource.get(), nullptr, &view, next->descriptors->GetCPUDescriptorHandleForHeapStart());
			DX::ThrowIfFailed(native->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(next->allocator.put())));
			DX::ThrowIfFailed(native->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, next->allocator.get(), pipeline.get(), IID_PPV_ARGS(next->commands.put())));
			DX::ThrowIfFailed(next->commands->Close());
			return next;
		}

		bool Begin(const NativeLLF::Frame& inventory)
		{
			if (inventory.sources.empty() || inventory.sources.size() != inventory.raster.size() || inventory.sources.size() > kClusterLightLimit) {
				invalidInputs.fetch_add(1, std::memory_order_relaxed);
				return false;
			}
			std::vector<WorldClusters::Sphere> envelopes;
			envelopes.reserve(inventory.sources.size());
			for (size_t i = 0; i < inventory.sources.size(); ++i) {
				const auto sphere = SphereAt(inventory, i);
				if (!WorldClusters::Valid(sphere)) {
					invalidInputs.fetch_add(1, std::memory_order_relaxed);
					return false;
				}
				envelopes.push_back(WorldClusters::Envelope(sphere));
			}
			const auto grid = WorldClusters::MakeGrid(envelopes);
			if (!grid) {
				invalidInputs.fetch_add(1, std::memory_order_relaxed);
				return false;
			}
			const uint64_t words = kClusterHeaderWords + uint64_t(grid->Count()) * kClusterStorageWords;
			const auto height = uint32_t((words + kClusterTextureWidth - 1) / kClusterTextureWidth);
			if (height > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION)
				return false;
			const auto available = std::ranges::find_if(slots, [&](const auto& slot) {
				return !slot || (slot.use_count() == 1 && GpuFenceRetired(ready.fence12.get(), slot->produced) &&
					GpuFenceRetired(consumed.fence12.get(), slot->read.load(std::memory_order_acquire)));
			});
			if (available == slots.end()) {
				busy.fetch_add(1, std::memory_order_relaxed);
				return false;
			}
			if (!*available || (*available)->height < height) {
				auto replacement = Allocate(height);
				if (!replacement)
					return false;
				*available = std::move(replacement);
			}
			building = *available;
			building->grid = *grid;
			building->envelopes = std::move(envelopes);
			building->sceneIdentity = inventory.sceneIdentity;
			building->cell = inventory.cell;
			building->nextCluster = 0;
			inProgress.store(true, std::memory_order_release);
			return true;
		}

		void RunStep(const NativeLLF::Frame& inventory)
		{
			ZoneScopedN("NativeLLF::WorldClusters::Prepare");
			if (closing.load(std::memory_order_acquire))
				return;
			try {
				if (!pipeline)
					Initialize();
				if (GpuDeviceRemoved(backend.d3d12Device.get())) {
					deviceRemovals.fetch_add(1, std::memory_order_relaxed);
					return;
				}
				// Never carry an unfinished cell into a different scene scope.
				if (building && (building->sceneIdentity != inventory.sceneIdentity || building->cell != inventory.cell)) {
					building.reset();
					inProgress.store(false, std::memory_order_release);
				}
				if (!building && !Begin(inventory))
					return;

				auto& slot = *building;
				const auto& grid = slot.grid;
				const uint32_t count = WorldClusters::StepSize(grid.Count() - slot.nextCluster, uint32_t(slot.envelopes.size()));
				const Constants constants{
					{ grid.origin[0], grid.origin[1], grid.origin[2], 0 },
					{ grid.extent[0], grid.extent[1], grid.extent[2], 0 },
					{ grid.size[0], grid.size[1], grid.size[2] }, uint32_t(slot.envelopes.size()), slot.nextCluster, count
				};
				const D3D12_RANGE noRead{ 0, 0 };
				void* mapped = nullptr;
				DX::ThrowIfFailed(slot.upload->Map(0, &noRead, &mapped));
				std::memcpy(mapped, &constants, sizeof(constants));
				if (!slot.nextCluster)
					std::memcpy(static_cast<std::byte*>(mapped) + kSphereOffset, slot.envelopes.data(), slot.envelopes.size() * sizeof(WorldClusters::Sphere));
				slot.upload->Unmap(0, nullptr);

				DX::ThrowIfFailed(slot.allocator->Reset());
				DX::ThrowIfFailed(slot.commands->Reset(slot.allocator.get(), pipeline.get()));
				auto* commands = slot.commands.get();
				auto output = CD3DX12_RESOURCE_BARRIER::Transition(slot.texture->resource.get(),
					D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
				commands->ResourceBarrier(1, &output);
				ID3D12DescriptorHeap* heaps[]{ slot.descriptors.get() };
				commands->SetDescriptorHeaps(1, heaps);
				commands->SetComputeRootSignature(root.get());
				const auto upload = slot.upload->GetGPUVirtualAddress();
				commands->SetComputeRootConstantBufferView(0, upload);
				commands->SetComputeRootShaderResourceView(1, upload + kSphereOffset);
				commands->SetComputeRootDescriptorTable(2, slot.descriptors->GetGPUDescriptorHandleForHeapStart());
				commands->Dispatch((count + kClusterThreads - 1) / kClusterThreads, 1, 1);
				const auto end = CD3DX12_RESOURCE_BARRIER::Transition(slot.texture->resource.get(),
					D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
				commands->ResourceBarrier(1, &end);
				DX::ThrowIfFailed(commands->Close());

				const auto value = ready.Next();
				ID3D12CommandList* lists[]{ commands };
				backend.commandQueue->ExecuteCommandLists(1, lists);
				slot.produced = kUntrackedFenceValue;
				DX::ThrowIfFailed(backend.commandQueue->Signal(ready.fence12.get(), value));
				slot.produced = value;
				slot.nextCluster += count;
				steps.fetch_add(1, std::memory_order_relaxed);
				submitted.store(building, std::memory_order_release);
				if (slot.nextCluster == grid.Count()) {
					building.reset();
					inProgress.store(false, std::memory_order_release);
				}
				failureLogged = false;
			} catch (...) {
				if (!failureLogged)
					logger::warn("[NativeLLF] World cluster preparation failed");
				failureLogged = true;
				dispatchFailures.fetch_add(1, std::memory_order_relaxed);
				// Retain submitted/untracked resources, and do not reset an open
				// failed command list into a future build.
				if (building) {
					for (auto& slot : slots) {
						if (slot != building)
							continue;
						std::vector dependencies{ FencePoint(ready.fence12.get(), slot->produced), FencePoint(consumed.fence12.get(), slot->read.load(std::memory_order_acquire)) };
						RetireAfterFences(std::tuple{ backend.commandQueue, root, pipeline, std::move(slot) }, backend.d3d12Device, std::move(dependencies));
						break;
					}
				}
				building.reset();
				inProgress.store(false, std::memory_order_release);
			}
		}
	};

	NativeClusters::~NativeClusters()
	{
		Reset();
	}

	bool NativeClusters::Compatible(const Slot& slot, const NativeLLF::Frame& inventory)
	{
		if (slot.sceneIdentity != inventory.sceneIdentity || slot.cell != inventory.cell ||
			slot.envelopes.size() != inventory.sources.size() || inventory.sources.size() != inventory.raster.size())
			return false;
		for (size_t i = 0; i < slot.envelopes.size(); ++i)
			if (!WorldClusters::Contains(slot.envelopes[i], SphereAt(inventory, i)))
				return false;
		return true;
	}

	void NativeClusters::Promote(const std::shared_ptr<State>& worker)
	{
		if (!worker)
			return;
		const auto pending = worker->submitted.load(std::memory_order_acquire);
		if (!pending || !FenceValueCompleted(true, worker->ready.fence12->GetCompletedValue(), pending->produced))
			return;
		if (pending->nextCluster == pending->grid.Count()) {
			previousCompleted = std::move(completed);
			completed = pending;
			worker->publications.fetch_add(1, std::memory_order_relaxed);
			worker->scheduler->RecordPublication(DX12::TaskLane::Clusters);
		}
		worker->submitted.store(nullptr, std::memory_order_release);
	}

	void NativeClusters::Request(uint32_t frame, std::shared_ptr<const NativeLLF::Frame> inventory)
	{
		if (!inventory || inventory->sources.empty())
			return;
		auto worker = state.load(std::memory_order_acquire);
		if (!worker) {
			const auto scheduler = DX12::GetTaskScheduler();
			if (!scheduler || !globals::d3d::device || !globals::d3d::context)
				return;
			worker = std::make_shared<State>();
			worker->scheduler = scheduler;
			worker->device.copy_from(globals::d3d::device);
			worker->context.copy_from(globals::d3d::context);
			state.store(worker, std::memory_order_release);
		}
		Promote(worker);
		if (lastScheduledFrame == frame || worker->submitted.load(std::memory_order_acquire) ||
			(!worker->inProgress.load(std::memory_order_acquire) &&
				((completed && Compatible(*completed, *inventory)) || (previousCompleted && Compatible(*previousCompleted, *inventory)))))
			return;
		if (worker->scheduled.exchange(true, std::memory_order_acq_rel))
			return;
		try {
			if (worker->scheduler->TrySubmit(DX12::TaskLane::Clusters, [worker, inventory = std::move(inventory)] {
				const SKSE::stl::scope_exit completedTask([&]() noexcept { worker->scheduled.store(false, std::memory_order_release); });
				if (worker->closing.load(std::memory_order_acquire) || globals::game::quitGame) {
					worker->scheduler->RecordCancellation(DX12::TaskLane::Clusters);
					return;
				}
				worker->RunStep(*inventory);
			})) {
				lastScheduledFrame = frame;
				return;
			}
		} catch (...) {}
		worker->scheduled.store(false, std::memory_order_release);
	}

	void NativeClusters::RetireCurrent(const std::shared_ptr<State>& worker)
	{
		currentFrame = UINT32_MAX;
		if (!current || !worker)
			return;
		ID3D11ShaderResourceView* empty = nullptr;
		worker->backend.d3d11Context->PSSetShaderResources(36, 1, &empty);
		worker->backend.d3d11Context->CSSetShaderResources(36, 1, &empty);
		const auto value = worker->consumed.Next();
		current->read.store(SUCCEEDED(worker->backend.d3d11Context->Signal(worker->consumed.fence11.get(), value)) ?
			value : kUntrackedFenceValue, std::memory_order_release);
		current.reset();
	}

	bool NativeClusters::Acquire(uint32_t frame, const NativeLLF::Frame& inventory, uint32_t* size)
	{
		std::fill_n(size, 3, 0u);
		const auto worker = state.load(std::memory_order_acquire);
		Promote(worker);
		const auto candidate = completed && Compatible(*completed, inventory) ? completed :
			previousCompleted && Compatible(*previousCompleted, inventory) ? previousCompleted : nullptr;
		if (candidate != current)
			RetireCurrent(worker);
		if (!candidate) {
			if (worker)
				worker->unculledFrames.fetch_add(1, std::memory_order_relaxed);
			return false;
		}
		current = candidate;
		currentFrame = frame;
		std::copy(current->grid.size.begin(), current->grid.size.end(), size);
		worker->reusedFrames.fetch_add(1, std::memory_order_relaxed);
		return true;
	}

	ID3D11ShaderResourceView* NativeClusters::Get(uint32_t frame) const
	{
		return current && currentFrame == frame ? current->texture->srv : nullptr;
	}

	ClusterResource NativeClusters::GetResource(uint32_t frame) const
	{
		return current && currentFrame == frame ? ClusterResource{ current->texture->resource.get(), current } : ClusterResource{};
	}

	void NativeClusters::Reset()
	{
		const auto worker = state.exchange(nullptr, std::memory_order_acq_rel);
		if (worker)
			worker->closing.store(true, std::memory_order_release);
		RetireCurrent(worker);
		completed.reset();
		previousCompleted.reset();
		lastScheduledFrame = UINT32_MAX;
	}

	json NativeClusters::GetStatus() const
	{
		const auto worker = state.load(std::memory_order_acquire);
		if (!worker)
			return json::object();
		return { { "publications", worker->publications.load(std::memory_order_relaxed) },
			{ "steps", worker->steps.load(std::memory_order_relaxed) },
			{ "busySlots", worker->busy.load(std::memory_order_relaxed) },
			{ "budgetDenied", worker->budgetDenied.load(std::memory_order_relaxed) },
			{ "invalidInputs", worker->invalidInputs.load(std::memory_order_relaxed) },
			{ "dispatchFailures", worker->dispatchFailures.load(std::memory_order_relaxed) },
			{ "deviceRemovals", worker->deviceRemovals.load(std::memory_order_relaxed) },
			{ "reusedFrames", worker->reusedFrames.load(std::memory_order_relaxed) },
			{ "unculledFrames", worker->unculledFrames.load(std::memory_order_relaxed) },
			{ "workerBusy", worker->scheduled.load(std::memory_order_relaxed) },
			{ "inProgress", worker->inProgress.load(std::memory_order_relaxed) } };
	}
}
