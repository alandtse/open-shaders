#include "DirectLighting.h"

#include "../InteriorSun.h"
#include "../NativeLLF/NativeLLF.h"
#include "../NativeLLF/NativeLightRenderer.h"
#include "DX12Control.h"
#include "DX12GpuRetirement.h"
#include "DX12NativeAcceleration.h"
#include "DX12NativeCharacterCasters.h"
#include "DX12NativeShadowTrace.h"
#include "Globals.h"
#include "GpuPass.h"
#include "GraphicsBackend.h"
#include "GraphicsInterop.h"
#include "IlluminationAtlas.h"
#include "IlluminationBins.h"
#include "IlluminationFilter.h"
#include "IlluminationGeometry.h"
#include "IlluminationLights.h"
#include "NativePipelineStartup.h"
#include "NativeResourceUpload.h"
#include "NativeShaders.h"
#include "State.h"
#include "Utils/D3D.h"
#include "VideoMemoryBudget.h"

#include <directx/d3dx12.h>
#include <span>
#include <stdexcept>
#include <utility>
#include <vector>

namespace DX12Native
{
	namespace
	{
		constexpr UINT kCommandSlots = 4;
		constexpr UINT kGroupSize = 8;
		constexpr UINT kInputViews = 2, kOutputViews = 4, kViews = kInputViews + kOutputViews;
		constexpr uint32_t kFilterToScreen = UINT32_MAX;
		constexpr std::array kFilterSteps{ 1u, 2u, 4u, 8u };
		constexpr DXGI_FORMAT kFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;
		constexpr uint64_t kTexelBytes = 8, kPackedTexelBytes = 4;

		enum RootSlot : UINT
		{
			StaticScene,
			MovingScene,
			Views,
			StaticHits,
			Lamps,
			Tiles,
			Materials,
			Inputs,
			Filter,
			MeasuredLamps,
			MovingHits,
			StaticAlpha,
			MovingAlpha,
			PreviousLamps,
			CoarseLights,
			PrimaryRecords,
			RootCount
		};

		// Same order as Shaders::kDirect.
		enum Kernel : size_t
		{
			Measure,
			Trace,
			Accumulate,
			Denoise,
			World,
			AccumulateSparse,
			KernelCount
		};
		static_assert(KernelCount == Shaders::kDirect.size() && KernelCount == Startup::kDirectKernels);

		struct FilterPass
		{
			uint32_t source, target, step;
		};

		struct Constants
		{
			Matrix previousViewProjection;
			ViewRays rays;
			float4 previousEye, previousAdjust;
			CasterBounds::Packed bounds;
			float4 sun;
			uint32_t width, height, stamp, lightCount;
			uint32_t staticCount, moving, clusters, sunEnabled;
			uint32_t signalCurrent, signalPrevious, guideCurrent, guidePrevious;
			std::array<std::array<int32_t, 4>, kDirectVolumeCascades> origin, previousOrigin;
			uint32_t samples, historyValid;
			float contactLength, microShadows;
			uint32_t staticTextures, glass, colouredSun;
			float authoredFill;
			uint32_t movingCount;
			uint32_t windowSun, exterior, reuseScreen;
			DX12::NativeFilterSettings filter;
			std::array<uint32_t, 2> reserved;
			uint32_t publishRaw, warmVolume, volumeCount, exposedVolume;
			uint32_t changedOccluders, suppressMovingContacts, hasThinSheets, canOwnDirect;
		};
		static_assert(sizeof(Constants) % 16 == 0);

		bool Reconstruct(const DX12::DirectLightingSettings& settings)
		{
			const auto& filter = settings.filter;
			return settings.mode != DX12::ReconstructionMode::Off &&
			       (filter.spatialStrength > 0.f || (filter.historyFrames && filter.historyWeight > 0.f));
		}

		struct Targets
		{
			UINT width, height;
			std::unique_ptr<WrappedResource> screen, volume;
			winrt::com_ptr<ID3D12Resource> work, packed;
			FilterRetry retry;

			Targets(const GraphicsBackend& backend, UINT w, UINT h) :
				width(w), height(h)
			{
				auto* device = backend.d3d12Device.get();
				D3D12_FEATURE_DATA_FORMAT_SUPPORT support{ kFormat };
				DX::ThrowIfFailed(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support)));
				if (!(support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD))
					throw std::runtime_error("RGBA16F UAV loads are unavailable");
				const uint64_t bytes = kTexelBytes * (uint64_t(w) * h * kDirectScreenSlices +
				                                      uint64_t(kDirectVolumeSide) * kDirectVolumeSide * kDirectVolumeSlices);
				if (bytes > VideoMemoryBudget::Query(device, 0).effectiveBytes)
					throw std::runtime_error("insufficient local memory for direct lighting");
				const auto wrap = [&](UINT x, UINT y, UINT layers, const char* name) {
					D3D11_TEXTURE2D_DESC desc{};
					desc.Width = x;
					desc.Height = y;
					desc.ArraySize = layers;
					desc.MipLevels = desc.SampleDesc.Count = 1;
					desc.Format = kFormat;
					desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
					return std::make_unique<WrappedResource>(desc, backend.d3d11Device.get(), device, name);
				};
				screen = wrap(w, h, kDirectScreenSlices, "DirectLighting::Screen");
				volume = wrap(kDirectVolumeSide, kDirectVolumeSide, kDirectVolumeSlices, "DirectLighting::Volume");
			}

			void PrepareFilter(ID3D12Device* device, bool enabled)
			{
				if (!enabled) {
					retry = {};
					work = nullptr;
					packed = nullptr;
					return;
				}
				const FilterRetry::Variant requested{ uint32_t(enabled) };
				if ((work && packed) || retry.Blocked(requested))
					return;
				try {
					AllocateFilter(device);
					retry = {};
				} catch (...) {
					if (!Util::CaughtOutOfMemory())
						throw;
					work = nullptr;
					packed = nullptr;
					retry.Fail(requested, "Direct reconstruction unavailable. Publishing raw visibility.");
				}
			}

			void AllocateFilter(ID3D12Device* device)
			{
				const UINT w = width, h = height;
				const uint64_t bytes = uint64_t(w) * h * (kPackedTexelBytes * kDirectPackedLayers + kTexelBytes * kDirectWorkLayers);
				if (bytes > VideoMemoryBudget::Query(device, 0).effectiveBytes)
					DX::ThrowIfFailed(E_OUTOFMEMORY);
				work = Util::CreateNativeResource(device, D3D12_HEAP_TYPE_DEFAULT,
					CD3DX12_RESOURCE_DESC::Tex2D(kFormat, w, h, UINT16(kDirectWorkLayers), 1, 1, 0, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS),
					D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"DirectLighting::Work");
				packed = Util::CreateNativeResource(device, D3D12_HEAP_TYPE_DEFAULT,
					CD3DX12_RESOURCE_DESC::Tex2D(DXGI_FORMAT_R32_UINT, w, h, UINT16(kDirectPackedLayers), 1, 1, 0, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS),
					D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"DirectLighting::PackedLight");
			}
		};

		constexpr uint32_t kFixtureProbeBudget = 16;

		struct FixtureChanges
		{
			static constexpr size_t kMaxRegions = 32;
			std::array<DX12::PreparationBounds, kMaxRegions> regions{};
			size_t count = 0;
			bool all = false;

			void Add(const DX12::RuntimeShape& item)
			{
				if (!item.shape || !item.shape->shadowCaster)
					return;
				if (!item.bounds.Valid()) {
					all = true;
					return;
				}
				if (count < regions.size()) {
					regions[count++] = item.bounds;
					return;
				}
				regions.back().Include(item.bounds.minX, item.bounds.minY);
				regions.back().Include(item.bounds.maxX, item.bounds.maxY);
			}

			void Compare(const DX12::Grid& before, const DX12::Grid& after)
			{
				if (before.preparedGeometryRevision != after.preparedGeometryRevision) {
					all = true;
					return;
				}
				auto old = std::span(before.runtimeShapes);
				auto now = std::span(after.runtimeShapes);
				while (!old.empty() && !now.empty() && old.front().shape == now.front().shape) {
					old = old.subspan(1);
					now = now.subspan(1);
				}
				while (!old.empty() && !now.empty() && old.back().shape == now.back().shape) {
					old = old.first(old.size() - 1);
					now = now.first(now.size() - 1);
				}
				for (const auto& item : old)
					Add(item);
				for (const auto& item : now)
					Add(item);
			}

			bool Affects(const float4& p, float radius, float limit) const
			{
				constexpr double kOriginBias = 1.0;
				const double reach = std::max<double>(kDirectProbeReach, limit + radius + kOriginBias);
				for (size_t i = 0; i < count; ++i) {
					const auto& box = regions[i];
					if (p.x + reach >= box.minX && p.x - reach <= box.maxX &&
						p.y + reach >= box.minY && p.y - reach <= box.maxY)
						return true;
				}
				return all;
			}
		};

		struct Fixture
		{
			std::array<uint32_t, 6> key;
			uint32_t index;
		};

#ifdef TRACY_ENABLE
		struct DirectTiming
		{
			enum Point : UINT { Begin, LampsReady, VolumeReady, VisibilityReady, ScreenReady, Count };
			winrt::com_ptr<ID3D12QueryHeap> queries;
			winrt::com_ptr<ID3D12Resource> readback;
			uint64_t frequency = 0;
			bool pending = false;

			void Prepare(const GraphicsBackend& backend)
			{
				auto* device = backend.d3d12Device.get();
				const D3D12_QUERY_HEAP_DESC desc{ D3D12_QUERY_HEAP_TYPE_TIMESTAMP, Count, 0 };
				if (FAILED(backend.commandQueue->GetTimestampFrequency(&frequency)) || !frequency ||
				    FAILED(device->CreateQueryHeap(&desc, IID_PPV_ARGS(queries.put()))))
					return;
				queries->SetName(L"DirectLighting::Timestamps");
				const auto heap = CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_READBACK);
				const auto buffer = CD3DX12_RESOURCE_DESC::Buffer(sizeof(uint64_t) * Count);
				if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer,
						D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(readback.put()))))
					queries = nullptr;
				else
					readback->SetName(L"DirectLighting::TimestampReadback");
			}

			void Mark(ID3D12GraphicsCommandList* list, Point point)
			{
				if (!queries)
					return;
				list->EndQuery(queries.get(), D3D12_QUERY_TYPE_TIMESTAMP, point);
				if (point == ScreenReady) {
					list->ResolveQueryData(queries.get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, Count, readback.get(), 0);
					pending = true;
				}
			}

			void Retire()
			{
				if (!std::exchange(pending, false))
					return;
				void* mapped = nullptr;
				const D3D12_RANGE read{ 0, sizeof(uint64_t) * Count };
				if (FAILED(readback->Map(0, &read, &mapped)))
					return;
				const auto* ticks = static_cast<const uint64_t*>(mapped);
				if (std::is_sorted(ticks, ticks + Count)) {
					const double scale = 1000.0 / double(frequency);
					TracyPlot("DX12.Direct.LampsGpuMs", double(ticks[LampsReady] - ticks[Begin]) * scale);
					TracyPlot("DX12.Direct.VolumeGpuMs", double(ticks[VolumeReady] - ticks[LampsReady]) * scale);
					TracyPlot("DX12.Direct.VisibilityGpuMs", double(ticks[VisibilityReady] - ticks[VolumeReady]) * scale);
					TracyPlot("DX12.Direct.ReconstructionGpuMs", double(ticks[ScreenReady] - ticks[VisibilityReady]) * scale);
				}
				const D3D12_RANGE none{};
				readback->Unmap(0, &none);
			}
		};
#endif

		struct Submission
		{
			std::shared_ptr<const ShadowMaskFrame> receiver;
			std::shared_ptr<const CharacterCasterFrame> moving;
			std::shared_ptr<const void> clusters;
			std::shared_ptr<Targets> targets;
			winrt::com_ptr<ID3D12CommandAllocator> allocator;
			winrt::com_ptr<ID3D12GraphicsCommandList> list;
			winrt::com_ptr<ID3D12DescriptorHeap> heap;
			winrt::com_ptr<ID3D12Resource> constants, lights, work, packed;
			HitUpload hits;
			std::shared_ptr<IlluminationBins> bins;
#ifdef TRACY_ENABLE
			DirectTiming timing;
#endif
			uint64_t completion = 0;
		};

		struct History
		{
			Matrix viewProjection;
			float4 eye, adjust;
			std::array<std::array<int32_t, 4>, kDirectVolumeCascades> origin{};
			uint32_t scope = 0, layer = 0, frame = 0;
			uint64_t revision = 0, alphaRevision = 0;
			bool sun = false, colouredSun = false, windowSun = false, filtered = false;
			uint32_t volumeStep = 0, priorityFrames = 0;
			std::array<uint32_t, kDirectVolumeCascades> phases{}, refill{};
			DX12::DirectLightingSettings settings;
		};

		UINT Groups(UINT pixels) { return (pixels + kGroupSize - 1) / kGroupSize; }
	}

	Startup::Program Startup::BuildDirect(ID3D12Device* device, bool)
	{
		CD3DX12_DESCRIPTOR_RANGE ranges[3]{};
		ranges[0].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, kInputViews, 2);
		ranges[1].Init(D3D12_DESCRIPTOR_RANGE_TYPE_UAV, kOutputViews, 0);
		ranges[2].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, kHitGeometrySlots, 0, 1);
		CD3DX12_ROOT_PARAMETER params[RootCount]{};
		params[StaticScene].InitAsShaderResourceView(0);
		params[MovingScene].InitAsShaderResourceView(1);
		params[Views].InitAsDescriptorTable(UINT(std::size(ranges)), ranges);
		params[StaticHits].InitAsShaderResourceView(4);
		params[Lamps].InitAsShaderResourceView(5);
		params[Tiles].InitAsShaderResourceView(6);
		params[Materials].InitAsShaderResourceView(7);
		params[Inputs].InitAsConstantBufferView(0);
		params[Filter].InitAsConstants(sizeof(FilterPass) / sizeof(uint32_t), 1);
		params[MeasuredLamps].InitAsUnorderedAccessView(kOutputViews);
		params[MovingHits].InitAsShaderResourceView(8);
		params[StaticAlpha].InitAsShaderResourceView(2, 2);
		params[MovingAlpha].InitAsShaderResourceView(3, 2);
		params[PreviousLamps].InitAsShaderResourceView(9);
		params[CoarseLights].InitAsShaderResourceView(10);
		params[PrimaryRecords].InitAsShaderResourceView(11);
		const CD3DX12_ROOT_SIGNATURE_DESC signature(RootCount, params);
		winrt::com_ptr<ID3DBlob> serialized, errors;
		DX::ThrowIfFailed(D3D12SerializeRootSignature(&signature, D3D_ROOT_SIGNATURE_VERSION_1, serialized.put(), errors.put()));
		Program program;
		DX::ThrowIfFailed(device->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(), IID_PPV_ARGS(program.root.put())));
		program.root->SetName(L"DirectLighting::Root");
		for (size_t i = 0; i < KernelCount; ++i) {
			const auto code = Shaders::kDirect[i].Read();
			D3D12_COMPUTE_PIPELINE_STATE_DESC description{};
			description.pRootSignature = program.root.get();
			description.CS = { code.data(), code.size() };
			DX::ThrowIfFailed(device->CreateComputePipelineState(&description, IID_PPV_ARGS(program.direct[i].put())));
			program.direct[i]->SetName(L"DirectLighting::Kernel");
		}
		return program;
	}

	struct DirectLightingPass::Resources
	{
		GraphicsBackend backend;
		Startup::Program program;
		SharedFence captured, traced;
		IlluminationAtlas atlas{ IlluminationAtlas::Content::Panes };
		std::array<Submission, kCommandSlots> submissions{};
		std::shared_ptr<Targets> current;
		std::optional<History> history;
		uint64_t lastSubmission = 0;
		LampClearances clearances;
		std::vector<HitLight> packedLights;
		std::vector<Fixture> previousFixtures, fixtures;
		std::array<winrt::com_ptr<ID3D12Resource>, 2> measuredLights;
		uint32_t measuredIndex = 0, fixtureScope = 0, firstProbe = 0;
		bool fixturesChanged = false, resetVisibility = false;
		uint64_t fixtureRevision = 0;
		std::shared_ptr<const DX12::Grid> fixtureGrid;

		explicit Resources(const GraphicsBackend& requested) :
			backend(requested)
		{
			auto* device = backend.d3d12Device.get();
			program = Startup::AcquireOrBuild(device, Startup::Stage::Direct, Startup::BuildDirect);
			captured.Create(device, backend.d3d11Device.get(), "DirectLighting::Captured");
			traced.Create(device, backend.d3d11Device.get(), "DirectLighting::Traced");
		}

		Submission* RetireCompleted(uint64_t completed)
		{
			Submission* available = nullptr;
			for (auto& slot : submissions) {
				if (slot.completion > completed)
					continue;
#ifdef TRACY_ENABLE
				if (slot.completion)
					slot.timing.Retire();
#endif
				slot.completion = 0;
				slot.receiver.reset();
				slot.moving.reset();
				slot.work = nullptr;
				slot.packed = nullptr;
				slot.clusters.reset();
				slot.targets.reset();
				if (!available)
					available = &slot;
			}
			return available;
		}

		Submission* Begin(UINT width, UINT height, bool reconstruct)
		{
			const auto completed = traced.fence12->GetCompletedValue();
			if (completed == UINT64_MAX)
				throw std::runtime_error("direct lighting device removed");
			auto* available = RetireCompleted(completed);
			TracyPlot("DX12.Direct.SlotBusy", int64_t(!available));
			if (!available)
				return nullptr;
			if (!current || current->width != width || current->height != height) {
				current = std::make_shared<Targets>(backend, width, height);
				history.reset();
			}
			auto& slot = *available;
			auto* device = backend.d3d12Device.get();
			if (slot.list) {
				DX::ThrowIfFailed(slot.allocator->Reset());
				DX::ThrowIfFailed(slot.list->Reset(slot.allocator.get(), nullptr));
			} else {
				const auto type = backend.commandQueue->GetDesc().Type;
				DX::ThrowIfFailed(device->CreateCommandAllocator(type, IID_PPV_ARGS(slot.allocator.put())));
				slot.allocator->SetName(L"DirectLighting::Allocator");
				DX::ThrowIfFailed(device->CreateCommandList(0, type, slot.allocator.get(), nullptr, IID_PPV_ARGS(slot.list.put())));
				slot.list->SetName(L"DirectLighting::Commands");
				const D3D12_DESCRIPTOR_HEAP_DESC heap{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kViews + kHitGeometrySlots, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE };
				DX::ThrowIfFailed(device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(slot.heap.put())));
				slot.heap->SetName(L"DirectLighting::Descriptors");
#ifdef TRACY_ENABLE
				slot.timing.Prepare(backend);
#endif
			}
			current->PrepareFilter(device, reconstruct);
			slot.work = current->work;
			slot.packed = current->packed;
			slot.targets = current;
			return available;
		}

		void MatchFixtures(const ShadowMaskFrame& receiver, std::vector<HitLight>& lights)
		{
			const auto& scene = *receiver.scene;
			const auto& grid = scene.inputs->residency;
			FixtureChanges changed;
			if (scene.scope != fixtureScope || !fixtureGrid || !grid)
				changed.all = true;
			else if (scene.ShadowRevision() != fixtureRevision)
				changed.Compare(*fixtureGrid, *grid);
			resetVisibility = changed.all;
			if (changed.all)
				previousFixtures.clear();
			fixtureScope = scene.scope;
			fixtureRevision = scene.ShadowRevision();
			fixtureGrid = grid;
			fixtures.clear();
			fixtures.reserve(lights.size());
			uint32_t hits = 0, probes = 0, deferred = 0;
			const auto count = uint32_t(lights.size());
			const auto first = firstProbe < count ? firstProbe : 0u;
			for (uint32_t offset = 0; offset < count; ++offset) {
				const uint32_t i = (first + offset) % count;
				auto& lamp = lights[i];
				lamp.reserved = 0;
				const float limit = lamp.colorClearance.w;
				if (!scene.illumination || !(limit > 0 && limit < kDirectCarriedLamp) || lamp.reference == kHitAnyFixture)
					continue;
				const auto& position = lamp.positionRadius;
				const float radius = lamp.attenuation.z > 0 ? lamp.attenuation.w : lamp.attenuation.y;
				const std::array key{ lamp.reference, std::bit_cast<uint32_t>(position.x), std::bit_cast<uint32_t>(position.y),
					std::bit_cast<uint32_t>(position.z), std::bit_cast<uint32_t>(radius), std::bit_cast<uint32_t>(limit) };
				const auto found = std::ranges::lower_bound(previousFixtures, key, {}, &Fixture::key);
				if (found != previousFixtures.end() && found->key == key && !changed.Affects(position, radius, limit)) {
					lamp.reserved = found->index + 1u;
					++hits;
				} else if (probes < kFixtureProbeBudget) {
					++probes;
					firstProbe = i + 1;
				} else {
					lamp.reserved = kDeferredFixture;
					++deferred;
					continue;
				}
				fixtures.push_back({ key, i });
			}
			std::ranges::sort(fixtures, {}, &Fixture::key);
			TracyPlot("DX12.Direct.FixtureCacheHits", int64_t(hits));
			TracyPlot("DX12.Direct.FixtureProbes", int64_t(probes));
			TracyPlot("DX12.Direct.FixtureDeferred", int64_t(deferred));
			fixturesChanged = deferred || hits != fixtures.size() || fixtures.size() != previousFixtures.size();
			previousFixtures.swap(fixtures);
		}

		ID3D12Resource* PackLights(Submission& slot, Constants& constants, const DX12::DirectLightingSettings& settings,
			const std::shared_ptr<const NativeLLF::Frame>& inventory)
		{
			ClusterResource cluster;
			auto& lights = packedLights;
			lights.clear();
			if (inventory && inventory->scope == slot.receiver->scene->scope && !inventory->sources.empty()) {
				const auto& renderer = NativeLLF::GetRenderer();
				cluster = renderer.GetCompletedClusterResource(*inventory);
				if (!cluster.owner || !cluster.resource || !cluster.size[0] ||
					!(cluster.resource->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS))
					cluster = {};
				const auto count = TracedLampCount(inventory->sources.size(), inventory->raster.size());
				lights.reserve(count);
				for (size_t i = 0; i < count; ++i) {
					const float gain = renderer.EmissionGain(slot.receiver->frame, inventory->revision, i);
					lights.push_back(PackDirectLight(inventory->sources[i], inventory->raster[i], settings, gain));
				}
			}
			constants.lightCount = uint32_t(lights.size());
			constants.clusters = cluster.resource != nullptr;
			clearances = { inventory, nullptr, constants.lightCount, nullptr };
			if (cluster.extraCount || (!cluster.resource && lights.size() > kClusterDirectIndices)) {
				if (!slot.bins || slot.bins.use_count() != 1)
					slot.bins = std::make_shared<IlluminationBins>();
				if (cluster.extraCount) {
					slot.bins->Patch(backend.d3d12Device.get(), std::span(cluster.extra).first(cluster.extraCount));
					constants.clusters = kPatchedClusters;
				} else {
					slot.bins->Update(backend.d3d12Device.get(), lights);
					clearances.coarse = slot.bins;
					constants.clusters = kCoarseClusters;
				}
			}
			TracyPlot("DX12.Direct.Lights", int64_t(constants.lightCount));
			TracyPlot("DX12.Direct.ClusterMode", int64_t(constants.clusters));
			MatchFixtures(*slot.receiver, lights);
			const auto bytes = lights.size() * sizeof(HitLight);
			auto* data = HitUpload::Reserve(slot.lights, backend.d3d12Device.get(), bytes, L"DirectLighting::Lights");
			if (bytes)
				Util::WriteNativeUpload(data, lights.data(), bytes);
			slot.clusters = std::move(cluster.owner);
			return cluster.resource;
		}

		void WriteViews(Submission& slot, ID3D12Resource* clusters)
		{
			auto* device = backend.d3d12Device.get();
			const auto step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
			CD3DX12_CPU_DESCRIPTOR_HANDLE handle(slot.heap->GetCPUDescriptorHandleForHeapStart());
			device->CreateShaderResourceView(slot.receiver->receiverDepth->resource.get(), nullptr, handle);
			handle.Offset(1, step);
			D3D12_SHADER_RESOURCE_VIEW_DESC view{};
			view.Format = DXGI_FORMAT_R32_UINT;
			view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
			view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			view.Texture2D.MipLevels = 1;
			device->CreateShaderResourceView(clusters, &view, handle);
			const auto bindOutput = [&](ID3D12Resource* output, DXGI_FORMAT format) {
				handle.Offset(1, step);
				D3D12_UNORDERED_ACCESS_VIEW_DESC empty{};
				empty.Format = format;
				empty.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
				empty.Texture2DArray.ArraySize = 1;
				device->CreateUnorderedAccessView(output, nullptr, output ? nullptr : &empty, handle);
			};
			bindOutput(slot.work.get(), kFormat);
			bindOutput(slot.targets->screen->resource.get(), kFormat);
			bindOutput(slot.targets->volume->resource.get(), kFormat);
			bindOutput(slot.packed.get(), DXGI_FORMAT_R32_UINT);
		}

		void ScheduleVolume(History& next, Constants& constants) const
		{
			constexpr int kMaxScroll = int(kDirectVolumeSide / 4u);
			bool valid = history && history->scope == next.scope && history->sun == next.sun &&
			             history->colouredSun == next.colouredSun && history->windowSun == next.windowSun &&
			             history->settings.characterCasters == next.settings.characterCasters;
			for (uint32_t c = 0; valid && c < kDirectVolumeCascades; ++c)
				for (uint32_t axis = 0; axis < 3; ++axis)
					if (std::abs(next.origin[c][axis] - history->origin[c][axis]) >= kMaxScroll)
						valid = false;

			const auto& previous = valid ? *history : next;
			constants.historyValid = valid;
			constants.origin = next.origin;
			constants.previousOrigin = previous.origin;
			if (valid) {
				next.volumeStep = previous.volumeStep + 1;
				next.phases = previous.phases;
				next.refill = previous.refill;
				next.priorityFrames = previous.priorityFrames ? previous.priorityFrames - 1 : 0;
			}
			const auto& a = previous.settings;
			const auto& b = next.settings;
			const bool changed = fixturesChanged || previous.revision != next.revision || previous.alphaRevision != next.alphaRevision ||
			                     a.allLampsCastShadows != b.allLampsCastShadows || a.fixtureClearance != b.fixtureClearance ||
			                     a.glowLamps != b.glowLamps || a.colouredShadows != b.colouredShadows ||
			                     a.lampSize != b.lampSize || a.sizeByReach != b.sizeByReach || a.stochastic != b.stochastic ||
			                     a.sunSoftness != b.sunSoftness || a.glowStrength != b.glowStrength;
			constexpr uint32_t kOuterCascades = kDirectVolumeCascades - 1;
			constexpr uint32_t kPriorityFrames = kOuterCascades * kDirectVolumePhases;
			constexpr int kCells = kDirectVolumeSide * kDirectVolumeSide * kDirectVolumeSide;
			constexpr int kPhaseCells = kCells / kDirectVolumePhases;
			constexpr int kScrollBudget = kPhaseCells / 2;
			if (!valid || changed)
				next.priorityFrames = kPriorityFrames;
			if (!valid)
				next.refill.fill(kDirectVolumePhases);
			const bool urgent = next.priorityFrames != 0;
			int remaining = kScrollBudget;
			[[maybe_unused]] int updates = 0;
			for (uint32_t c = 0; c < kDirectVolumeCascades; ++c) {
				const uint32_t interval = 1u << c;
				const bool refresh = urgent ? (c == 0 || c == 1 + next.volumeStep % kOuterCascades) :
				                              (next.volumeStep + 1u) % interval == interval / 2u;
				if (valid && !refresh && next.origin[c] == previous.origin[c])
					continue;
				constants.origin[constants.volumeCount++][3] = int32_t(c);
				const int phase = refresh ? int(next.phases[c]++ % kDirectVolumePhases) : -1;
				constants.previousOrigin[c][3] = phase;
				int overlap = 1, refreshed = 1;
				for (uint32_t axis = 0; axis < 3; ++axis) {
					const int begin = std::max(next.origin[c][axis], previous.origin[c][axis]);
					const int count = int(kDirectVolumeSide) - std::abs(next.origin[c][axis] - previous.origin[c][axis]);
					overlap *= count;
					if (refresh)
						refreshed *= (count + ((begin & 1) == ((phase >> axis) & 1))) / 2;
				}
				const int entering = kCells - overlap - (refresh ? kPhaseCells - refreshed : 0);
				if (valid && entering <= remaining) {
					constants.exposedVolume |= 1u << c;
					remaining -= entering;
					updates += entering;
				} else if (entering) {
					next.refill[c] = kDirectVolumePhases;
					next.priorityFrames = kPriorityFrames;
				}
				if (!next.refill[c])
					constants.warmVolume |= 1u << c;
				else if (refresh)
					--next.refill[c];
				if (refresh)
					updates += kPhaseCells;
			}
			TracyPlot("DX12.Direct.VolumeCells", int64_t(updates));
			TracyPlot("DX12.Direct.ScrollCells", int64_t(kScrollBudget - remaining));
			TracyPlot("DX12.Direct.VolumeCold", int64_t(!valid));
		}

		void BuildConstants(const Submission& slot, Constants& constants, const DX12::DirectLightingSettings& settings)
		{
			const auto& receiver = *slot.receiver;
			const auto& camera = receiver.camera;
			constants.bounds = slot.moving ? slot.moving->bounds.Pack() : CasterBounds::Packed{};
			constants.width = receiver.width;
			constants.height = receiver.height;
			constants.stamp = globals::state->frameCount + 1u;
			constants.moving = slot.moving ? 1u : 0u;
			// Signed depth distinguishes movers from the room but cannot identify which mover cast a contact.
			constants.suppressMovingContacts = !settings.characterCasters && slot.moving &&
			                                   (slot.moving->actorSource || slot.moving->playerSource);
			constants.publishRaw = !slot.work;
			constants.samples = uint32_t(std::round(settings.samples));
			constants.filter = settings.filter;
			constants.contactLength = settings.contactShadows ? settings.contactLength : 0.0f;
			constants.microShadows = settings.microShadows;
			constants.authoredFill = globals::features::dx12Control.AuthoredFill();
			constants.exterior = globals::game::tes && !globals::game::tes->interiorCell;
			const auto* scene = globals::game::smState ? globals::game::smState->shadowSceneNode[0] : nullptr;
			const auto* sunLight = scene ? scene->GetRuntimeData().sunLight : nullptr;
			auto* directional = sunLight ? skyrim_cast<RE::NiDirectionalLight*>(sunLight->light.get()) : nullptr;
			if (settings.dominantLight && directional && (constants.exterior || globals::features::interiorSun.IsActiveInteriorSun())) {
				auto toSun = -directional->GetWorldDirection();
				if (toSun.Unitize() > FLT_EPSILON) {
					constants.sun = { toSun.x, toSun.y, toSun.z, settings.stochastic ? SunSpread(settings.sunSoftness) : 0.0f };
					constants.sunEnabled = 1;
					constants.windowSun = !constants.exterior && globals::features::interiorSun.SunNeedsWindow();
				}
			}
			constants.colouredSun = settings.colouredShadows && receiver.scene->illumination && constants.sunEnabled;
			History next{ camera.CameraViewProjUnjittered, constants.rays.eye, camera.CameraPosAdjust };
			for (uint32_t cascade = 0; cascade < kDirectVolumeCascades; ++cascade)
				next.origin[cascade] = DirectVolumeOrigin(next.eye, cascade);
			next.scope = receiver.scene->scope;
			next.frame = receiver.frame;
			next.revision = receiver.scene->ShadowRevision();
			next.alphaRevision = receiver.cutouts->staticRevision;
			next.sun = constants.sunEnabled != 0;
			next.colouredSun = constants.colouredSun != 0;
			next.windowSun = constants.windowSun != 0;
			next.filtered = !constants.publishRaw;
			next.settings = settings;
			ScheduleVolume(next, constants);
			const bool valid = history && constants.historyValid && history->settings == settings && !globals::state->ShouldResetHistory();
			const auto& previous = valid ? *history : next;
			next.layer = history ? history->layer ^ 1u : 0u;
			constants.previousViewProjection = previous.viewProjection;
			constants.previousEye = previous.eye;
			constants.previousAdjust = previous.adjust;
			constants.reuseScreen = valid && next.filtered && previous.filtered && previous.frame + 1u == next.frame &&
			                        !resetVisibility;
			constants.changedOccluders = previous.revision != next.revision || previous.alphaRevision != next.alphaRevision;
			constants.signalCurrent = kDirectSignalLayer + next.layer;
			constants.signalPrevious = kDirectSignalLayer + (next.layer ^ 1u);
			constants.guideCurrent = kDirectGuideLayer + next.layer;
			constants.guidePrevious = kDirectGuideLayer + (next.layer ^ 1u);
			TracyPlot("DX12.Direct.ReuseScreen", int64_t(constants.reuseScreen));
			TracyPlot("DX12.Direct.Raw", int64_t(constants.publishRaw));
			history = next;
		}

		void BindHits(Submission& slot, Constants& constants, const DX12::DirectLightingSettings& settings)
		{
			const auto& scene = *slot.receiver->scene;
			const auto geometry = scene.illumination;
			const auto* moving = slot.moving.get();
			auto* device = backend.d3d12Device.get();
			auto* list = slot.list.get();
			if (geometry) {
				constants.staticCount = uint32_t(scene.inputs->geometry.size());
				constants.staticTextures = uint32_t(geometry->paths.size());
			}
			if (settings.colouredShadows)
				constants.glass = (geometry && scene.inputs->translucent ? kDirectStaticGlass : 0u) | (moving && moving->HasTranslucent() ? kDirectMovingGlass : 0u);
			auto* primary = slot.receiver->materialHits.get();
			const bool needMoving = moving && (constants.canOwnDirect || moving->HasCutout() || moving->HasTranslucent() || (primary && moving->HasThinSheet()));
			const auto surfaces = needMoving ? std::span(moving->surfaces) : std::span<const CharacterSurface>{};
			constants.movingCount = uint32_t(surfaces.size());
			const CD3DX12_CPU_DESCRIPTOR_HANDLE pages(slot.heap->GetCPUDescriptorHandleForHeapStart(), kViews,
				device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV));
			const auto dynamic = slot.hits.BindGeometry(device, pages, geometry, surfaces, false, true)->GetGPUVirtualAddress();
			const auto& cutouts = *slot.receiver->cutouts;
			auto* tiles = atlas.Update(device, list, slot.hits, scene.scope, geometry, *cutouts.textures);
			constants.hasThinSheets = primary && ((geometry && geometry->coverage.hasThinSheet) ||
			                                     (constants.movingCount && slot.hits.movingCoverage.hasThinSheet));
			list->SetComputeRootShaderResourceView(PrimaryRecords, (constants.hasThinSheets || constants.canOwnDirect) ? primary->GetGPUVirtualAddress() : dynamic);
			list->SetComputeRootShaderResourceView(StaticHits, geometry ? geometry->directory->GetGPUVirtualAddress() : dynamic);
			list->SetComputeRootShaderResourceView(MovingHits, dynamic);
			cutouts.Bind(list, StaticAlpha, dynamic);
			list->SetComputeRootShaderResourceView(Tiles, tiles->GetGPUVirtualAddress());
			list->SetComputeRootShaderResourceView(Materials, slot.hits.materials->GetGPUVirtualAddress());
		}

		void MeasureLamps(Submission& slot, uint32_t count)
		{
			auto* list = slot.list.get();
			list->SetComputeRootShaderResourceView(Lamps, slot.lights->GetGPUVirtualAddress());
			if (!count)
				return;
			// Both lighting passes use this queue, so each inventory can read its predecessor before the next overwrite.
			for (auto& table : measuredLights)
				if (!table)
					table = Util::CreateNativeResource(backend.d3d12Device.get(), D3D12_HEAP_TYPE_DEFAULT,
						CD3DX12_RESOURCE_DESC::Buffer(sizeof(HitLight) * kClusterLightLimit, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS),
						D3D12_RESOURCE_STATE_COMMON, L"DirectLighting::MeasuredLamps");
			list->SetComputeRootShaderResourceView(PreviousLamps, measuredLights[measuredIndex]->GetGPUVirtualAddress());
			measuredIndex ^= 1u;
			const auto& measured = measuredLights[measuredIndex];
			auto barrier = CD3DX12_RESOURCE_BARRIER::Transition(measured.get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
			list->ResourceBarrier(1, &barrier);
			list->SetComputeRootUnorderedAccessView(MeasuredLamps, measured->GetGPUVirtualAddress());
			list->SetPipelineState(program.direct[Measure].get());
			list->Dispatch(count, 1, 1);
			barrier = CD3DX12_RESOURCE_BARRIER::Transition(measured.get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			list->ResourceBarrier(1, &barrier);
			list->SetComputeRootShaderResourceView(Lamps, measured->GetGPUVirtualAddress());
			clearances.lamps = measured;
		}

		void Record(Submission& slot, const DX12::DirectLightingSettings& settings,
			const std::shared_ptr<const NativeLLF::Frame>& inventory, bool canOwnDirect)
		{
			auto* device = backend.d3d12Device.get();
			auto* list = slot.list.get();
			const auto& receiver = *slot.receiver;
			Constants constants{};
			const auto& camera = receiver.camera;
			constants.rays = BuildViewRays(camera.CameraProjInverse, camera.CameraViewInverse, receiver.width, receiver.height);
			constants.rays.eye += camera.CameraPosAdjust;
			WriteViews(slot, PackLights(slot, constants, settings, inventory));
			BuildConstants(slot, constants, settings);
			constants.canOwnDirect = canOwnDirect && receiver.materialHits;
			ID3D12DescriptorHeap* heaps[]{ slot.heap.get() };
			list->SetDescriptorHeaps(1, heaps);
			list->SetComputeRootSignature(program.root.get());
			BindHits(slot, constants, settings);
			auto* inputs = HitUpload::Reserve(slot.constants, device, sizeof(constants), L"DirectLighting::Constants");
			Util::WriteNativeUpload(inputs, &constants, sizeof(constants));
			const auto scene = receiver.sceneAddress;
			list->SetComputeRootShaderResourceView(StaticScene, scene);
			list->SetComputeRootShaderResourceView(MovingScene, slot.moving ? slot.moving->acceleration->GetGPUVirtualAddress() : scene);
			list->SetComputeRootDescriptorTable(Views, slot.heap->GetGPUDescriptorHandleForHeapStart());
			list->SetComputeRootConstantBufferView(Inputs, inputs->GetGPUVirtualAddress());
			list->SetComputeRootShaderResourceView(CoarseLights, constants.clusters >= kCoarseClusters ?
				slot.bins->Address() : slot.lights->GetGPUVirtualAddress());
#ifdef TRACY_ENABLE
			slot.timing.Mark(list, DirectTiming::Begin);
#endif
			MeasureLamps(slot, constants.lightCount);
#ifdef TRACY_ENABLE
			slot.timing.Mark(list, DirectTiming::LampsReady);
#endif

			auto& targets = *slot.targets;
			D3D12_RESOURCE_BARRIER outputs[]{
				CD3DX12_RESOURCE_BARRIER::Transition(targets.screen->resource.get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
				CD3DX12_RESOURCE_BARRIER::Transition(targets.volume->resource.get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
			};
			list->ResourceBarrier(UINT(std::size(outputs)), outputs);
			list->SetPipelineState(program.direct[World].get());
			list->Dispatch(kDirectVolumeGroups, kDirectVolumeGroups, kDirectVolumeGroups * constants.volumeCount);
#ifdef TRACY_ENABLE
			slot.timing.Mark(list, DirectTiming::VolumeReady);
#endif
			const D3D12_RESOURCE_BARRIER written[]{
				CD3DX12_RESOURCE_BARRIER::UAV(targets.work.get()),
				CD3DX12_RESOURCE_BARRIER::UAV(targets.packed.get())
			};
			const auto screen = [&](Kernel kernel) {
				if (slot.work)
					list->ResourceBarrier(UINT(std::size(written)), written);
				list->SetPipelineState(program.direct[kernel].get());
				list->Dispatch(Groups(targets.width), Groups(targets.height), 1);
			};
			const auto filter = [&](FilterPass pass) {
				list->SetComputeRoot32BitConstants(Filter, sizeof(pass) / sizeof(uint32_t), &pass, 0);
				screen(Denoise);
			};
			if (constants.hasThinSheets || constants.canOwnDirect) {
				const auto ready = CD3DX12_RESOURCE_BARRIER::Transition(receiver.materialHits.get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
				list->ResourceBarrier(1, &ready);
			}
			screen(Trace);
#ifdef TRACY_ENABLE
			slot.timing.Mark(list, DirectTiming::VisibilityReady);
#endif
			const bool reconstruct = !constants.publishRaw;
			const bool performance = settings.mode == DX12::ReconstructionMode::Performance;
			uint32_t source = kDirectScratchLayer;
			if (reconstruct && settings.filter.historyFrames && settings.filter.historyWeight > 0.f) {
				screen(performance ? AccumulateSparse : Accumulate);
				source = settings.filter.historyFrames == 1 ? kDirectSecondScratch : constants.signalCurrent;
			}
			if (reconstruct && settings.filter.spatialStrength > 0.f) {
				const size_t count = kFilterSteps.size() - size_t(performance);
				for (size_t i = 0; i < count; ++i) {
					const auto scratch = source == kDirectScratchLayer ? kDirectSecondScratch : kDirectScratchLayer;
					const auto target = i + 1 == count ? kFilterToScreen : scratch;
					filter({ source, target, kFilterSteps[i] });
					source = target;
				}
			} else if (reconstruct) {
				filter({ source, kFilterToScreen, 0 });
			}
			if (constants.hasThinSheets || constants.canOwnDirect) {
				const auto release = CD3DX12_RESOURCE_BARRIER::Transition(receiver.materialHits.get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
				list->ResourceBarrier(1, &release);
			}
			for (auto& barrier : outputs)
				std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
			list->ResourceBarrier(UINT(std::size(outputs)), outputs);
#ifdef TRACY_ENABLE
			slot.timing.Mark(list, DirectTiming::ScreenReady);
#endif
			DX::ThrowIfFailed(list->Close());
		}

		void Execute(Submission& slot)
		{
			auto* context = backend.d3d11Context.get();
			auto* queue = backend.commandQueue.get();
			DX::ThrowIfFailed(context->Signal(captured.fence11.get(), captured.Next()));
			context->Flush();
			// The primary fence already follows both scene builds. DX11 only fences the previous output readers.
			WaitForProducer(queue, slot.receiver->receiverFence.get(), slot.receiver->readyValue);
			WaitForProducer(queue, captured.fence12.get(), captured.value);
			ID3D12CommandList* lists[]{ slot.list.get() };
			queue->ExecuteCommandLists(1, lists);
			lastSubmission = slot.completion = kUntrackedFenceValue;
			DX::ThrowIfFailed(queue->Signal(traced.fence12.get(), traced.Next()));
			lastSubmission = slot.completion = traced.value;
			DX::ThrowIfFailed(context->Wait(traced.fence11.get(), lastSubmission));
		}
	};

	DirectLightingPass::~DirectLightingPass()
	{
		Reset();
	}

	void DirectLightingPass::Reset()
	{
		replacement.Stop();
		unshadowed = nullptr;
		unshadowedFailed = false;
		failed = false;
		tracedFrame = UINT32_MAX;
		if (auto held = std::move(resources)) {
			auto device = held->backend.d3d12Device;
			auto dependency = FencePoint(held->traced.fence12.get(), held->lastSubmission);
			RetireAfterFences(std::move(held), std::move(device), { std::move(dependency) });
		}
	}

	void DirectLightingPass::RetireCompleted()
	{
		if (!resources)
			return;
		if (const auto completed = resources->traced.fence12->GetCompletedValue(); completed != UINT64_MAX)
			resources->RetireCompleted(completed);
	}

	bool DirectLightingPass::Submit(const GraphicsBackend& backend, const std::shared_ptr<const ShadowMaskFrame>& receiver,
		const DX12::DirectLightingSettings& settings, bool canOwnDirect)
	{
		if (failed || !receiver || !receiver->receiverFence || !receiver->readyValue || !receiver->scene || !receiver->scene->inputs ||
			!receiver->sceneAddress || !receiver->receiverDepth || !receiver->cutouts || !receiver->width || !receiver->height)
			return false;
		if (!settings.enabled || !settings.shadows)
			return false;
		EndUnshadowed();
		if (!resources && Startup::Pending(backend.d3d12Device.get(), Startup::Stage::Direct))
			return false;
		const auto& renderer = NativeLLF::GetRenderer();
		const auto inventory = renderer.DirectInventory(receiver->frame);
		if (!inventory || inventory->scope != receiver->scene->scope || inventory->raster.size() != renderer.GetCommonBufferData().ClusteredLightCount)
			return false;
		CS_GPU_PASS("DirectLighting::Trace");
		try {
			if (!resources)
				resources = std::make_shared<Resources>(backend);
			auto* slot = resources->Begin(receiver->width, receiver->height, Reconstruct(settings));
			if (!slot) {
				CancelDelivery();
				return false;
			}
			slot->receiver = receiver;
			slot->moving = receiver->characters;
			resources->Record(*slot, settings, inventory, canOwnDirect);
			resources->Execute(*slot);
			tracedFrame = receiver->frame;
			replacement.Deliver(receiver->frame);
			return true;
		} catch (const std::exception& error) {
			logger::error("[Direct Lighting] {}. Shadow maps return until the next reset.", error.what());
			failed = true;
			replacement.Stop();
			return false;
		}
	}

	void DirectLightingPass::CancelDelivery()
	{
		if (unshadowed)
			return;
		if (globals::game::graphicsState)
			replacement.Expire(globals::game::graphicsState->GetFrameCount());
		else
			replacement.Stop();
		tracedFrame = UINT32_MAX;
	}

	void DirectLightingPass::SubmitUnshadowed(uint32_t frame)
	{
		if (resources || failed)
			Reset();
		auto* device = globals::d3d::device;
		if (!device || unshadowedFailed) {
			replacement.Stop();
			return;
		}
		replacement.Deliver(frame);
		const float fill = globals::features::dx12Control.AuthoredFill();
		if (unshadowed && unshadowedFill == fill)
			return;
		try {
			D3D11_TEXTURE2D_DESC desc{};
			desc.Width = desc.Height = desc.MipLevels = desc.SampleDesc.Count = 1;
			desc.ArraySize = kDirectUnshadowedSlices;
			desc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
			desc.Usage = D3D11_USAGE_IMMUTABLE;
			desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			const float4 options{ 0.f, 0.f, fill, 1.f };
			std::array<D3D11_SUBRESOURCE_DATA, kDirectUnshadowedSlices> data{};
			data.fill({ &options, sizeof(options), 0 });
			winrt::com_ptr<ID3D11Texture2D> texture;
			DX::ThrowIfFailed(device->CreateTexture2D(&desc, data.data(), texture.put()));
			Util::SetResourceName(texture.get(), "DirectLighting::Unshadowed");
			winrt::com_ptr<ID3D11ShaderResourceView> view;
			DX::ThrowIfFailed(device->CreateShaderResourceView(texture.get(), nullptr, view.put()));
			Util::SetResourceName(view.get(), "DirectLighting::Unshadowed SRV");
			unshadowed = std::move(view);
			unshadowedFill = fill;
		} catch (const std::exception& error) {
			logger::error("[Direct Lighting] Cannot bind unshadowed lighting: {}. Shadow maps return until the next reset.", error.what());
			unshadowedFailed = true;
			replacement.Stop();
		}
	}

	void DirectLightingPass::EndUnshadowed()
	{
		if (unshadowed || unshadowedFailed)
			Reset();
	}

	LampClearances DirectLightingPass::Clearances(uint32_t frame) const
	{
		return resources && tracedFrame == frame ? resources->clearances : LampClearances{};
	}

	ID3D11ShaderResourceView* DirectLightingPass::VolumeView(uint32_t frame) const
	{
		if (!replacement.Active(frame))
			return nullptr;
		if (unshadowed)
			return unshadowed.get();
		return resources && resources->current ? resources->current->volume->srv : nullptr;
	}

	void DirectLightingPass::Bind(uint32_t frame)
	{
		auto* context = globals::d3d::context;
		auto* volume = VolumeView(frame);
		ID3D11ShaderResourceView* views[]{ volume && resources && tracedFrame == frame ? resources->current->screen->srv : nullptr, volume };
		static_assert(DIRECT_LIGHTING_VOLUME_SLOT == DIRECT_LIGHTING_SCREEN_SLOT + 1);
		context->PSSetShaderResources(DIRECT_LIGHTING_SCREEN_SLOT, UINT(std::size(views)), views);
		BindCompute(context, frame);
	}

	void DirectLightingPass::BindCompute(ID3D11DeviceContext* context, uint32_t frame, bool receivers) const
	{
		auto* volume = VolumeView(frame);
		auto* screen = receivers && volume && !unshadowed && resources && resources->current && tracedFrame == frame ?
		                   resources->current->screen->srv : nullptr;
		ID3D11ShaderResourceView* views[]{ screen, volume };
		context->CSSetShaderResources(DIRECT_LIGHTING_SCREEN_SLOT, UINT(std::size(views)), views);
	}

	void DirectLightingPass::BindPixel(ID3D11DeviceContext* context, uint32_t frame) const
	{
		ID3D11ShaderResourceView* views[]{ nullptr, VolumeView(frame) };
		context->PSSetShaderResources(DIRECT_LIGHTING_SCREEN_SLOT, UINT(std::size(views)), views);
	}
}
