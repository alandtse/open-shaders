#include "DX12NativeShadowTrace.h"
#include "DX12NativeCharacterCasters.h"
#include "DX12GpuRetirement.h"
#include "../NativeLLF/NativeLLF.h"
#include "Utils/D3D.h"
#include "Utils/FileSystem.h"
#include "Utils/TracyZones.h"
#include "VideoMemoryBudget.h"

#include <Windows.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <directx/d3dx12.h>
#include <stdexcept>
#include <tuple>

namespace DX12Native
{
	namespace
	{
		constexpr UINT kDescriptors = 21;
		struct Camera { Matrix inverseProjection, inverseView; float4 positionAdjust; };
		struct Constants
		{
			Camera camera;
			uint32_t width, height, frame, lights;
			uint32_t words, traceStride, dynamicEnabled, firstPerson;
			uint32_t paddingSamples; float reach, nearExclusion, paddingEmitter;
			float primaryNear, primaryFar, receiverBias, emitterBias;
			uint32_t rooms, padding[3];
		};
		static_assert(sizeof(Camera) == 144 && sizeof(Constants) == 224);
		struct Reconstruction { uint32_t width, height; float absoluteTolerance, relativeTolerance; };
		constexpr UINT kReconstructionOffset = 512;
		constexpr UINT kTimingCount = 3;
		constexpr float kBudgetReserveMs = 0.4f;
		constexpr size_t kBudgetHistory = 16;
		constexpr size_t kConsumerQueryCount = 8;
		uint64_t QpcNow()
		{
			LARGE_INTEGER value{};
			return QueryPerformanceCounter(&value) ? uint64_t(value.QuadPart) : 0;
		}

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
			winrt::com_ptr<ID3D12Resource> emitters, flags, rooms;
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
			if (resource->GetDesc().DepthOrArraySize > 1) {
				desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
				desc.Texture2DArray.MipLevels = 1;
				desc.Texture2DArray.ArraySize = resource->GetDesc().DepthOrArraySize;
			} else {
				desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
				desc.Texture2D.MipLevels = 1;
			}
			device->CreateShaderResourceView(resource, &desc, cpu);
		}
		void TextureUav(ID3D12Device* device, ID3D12Resource* resource, D3D12_CPU_DESCRIPTOR_HANDLE cpu)
		{
			D3D12_UNORDERED_ACCESS_VIEW_DESC desc{};
			desc.Format = resource->GetDesc().Format;
			if (resource->GetDesc().DepthOrArraySize > 1) {
				desc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
				desc.Texture2DArray.ArraySize = resource->GetDesc().DepthOrArraySize;
			} else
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
		std::atomic<uint32_t> lightCount{ 0 }, traceStride{ 1 };
		std::atomic<std::shared_ptr<const ShadowMaskFrame>> published;
		GraphicsBackend backend;
		SharedFence ready;
		winrt::com_ptr<ID3D12RootSignature> traceRoot, reconstructionRoot;
		winrt::com_ptr<ID3D12PipelineState> tracePipeline, reconstructionPipeline;
		std::array<std::shared_ptr<ShadowMaskFrame>, 4> slots;
		std::shared_ptr<const LightResources> lights;
		VideoMemoryBudget budget;
		uint64_t gpuFrequency = 0, qpcFrequency = 0;
		uint32_t density = 8, overrun = 0, headroom = 0;
		uint32_t historyCount = 0, historyCursor = 0;
		std::array<float, kBudgetHistory> costs{}, budgets{};
		std::atomic<uint32_t> lastDensity{ 8 };
		std::atomic<float> lastGpuMs{ 0 }, lastBudgetMs{ 0 }, lastQueueMs{ 0 };
		struct ConsumerQuery
		{
			winrt::com_ptr<ID3D11Query> disjoint, before, after;
			uint64_t generation = 0, serial = 0;
			uint32_t frame = 0;
			bool pending = false, readyAtBind = false, waitSucceeded = false;
		};
		std::array<ConsumerQuery, kConsumerQueryCount> consumerQueries{};
		size_t consumerQueryCursor = 0;
		uint64_t consumerGeneration = 0, consumerSerial = 0, lastConsumerSerial = 0;
		bool consumerQueriesAvailable = false;
		std::atomic<float> lastConsumerDependencyMs{ -1.0f };
		std::atomic<bool> lastConsumerReadyAtBind{ false };
		std::atomic<uint32_t> lastConsumerTimingFrame{ UINT32_MAX };
		std::atomic<uint64_t> invalidConsumerSamples{ 0 }, droppedConsumerSamples{ 0 };
		bool adaptive = false;
		uint32_t previousWidth = 0, previousHeight = 0, previousMinimum = 4, previousStride = 1;
		bool previousReconstruct = false;
		uint64_t previousScope = 0;
		float previousUtilization = 0.7f;

		void ResetHistory()
		{
			historyCount = historyCursor = overrun = headroom = 0;
		}

		void ConfigureBudget(const ShadowTraceControls& controls, uint64_t scope)
		{
			const bool enabled = controls.dynamicBudget && controls.reconstruct && gpuFrequency && qpcFrequency;
			const auto minimum = std::clamp(controls.minimumDensity, 4u, 8u);
			const auto utilization = std::isfinite(controls.budgetUtilization) ? std::clamp(controls.budgetUtilization, 0.25f, 1.0f) : 0.7f;
			const auto stride = controls.reconstruct && !enabled ? std::clamp(controls.traceStride, 1u, 3u) : 1u;
			if (enabled != adaptive || previousWidth != controls.viewportWidth || previousHeight != controls.viewportHeight ||
				previousScope != scope || previousMinimum != minimum || previousUtilization != utilization ||
				previousReconstruct != controls.reconstruct || previousStride != stride) {
				adaptive = enabled;
				density = 8;
				ResetHistory();
				for (auto& slot : slots)
					if (slot)
						slot->timingPending = false;
				previousWidth = controls.viewportWidth;
				previousHeight = controls.viewportHeight;
				previousScope = scope;
				previousMinimum = minimum;
				previousUtilization = utilization;
				previousReconstruct = controls.reconstruct;
				previousStride = stride;
				lastGpuMs.store(0, std::memory_order_relaxed);
				lastQueueMs.store(0, std::memory_order_relaxed);
				lastBudgetMs.store(0, std::memory_order_relaxed);
				++consumerGeneration;
				lastConsumerDependencyMs.store(-1.0f, std::memory_order_relaxed);
				lastConsumerReadyAtBind.store(false, std::memory_order_relaxed);
				lastConsumerTimingFrame.store(UINT32_MAX, std::memory_order_relaxed);
			}
		}

		void ReadTiming(ShadowMaskFrame& f)
		{
			if (!f.timingPending)
				return;
			f.timingPending = false;
			if (!gpuFrequency || !qpcFrequency || !f.submitQpc || !f.timingReadback)
				return;
			const D3D12_RANGE read{ 0, sizeof(uint64_t) * kTimingCount };
			void* data = nullptr;
			if (FAILED(f.timingReadback->Map(0, &read, &data)))
				return;
			std::array<uint64_t, kTimingCount> ticks{};
			std::memcpy(ticks.data(), data, sizeof(ticks));
			const D3D12_RANGE noWrite{};
			f.timingReadback->Unmap(0, &noWrite);
			if (ticks[0] > ticks[1] || ticks[1] > ticks[2])
				return;
			const float gpuMs = float(double(ticks[2] - ticks[0]) * 1000.0 / double(gpuFrequency));
			// Calibration is optional; when unavailable, count measured GPU work
			// only. The consumer CPU submission timestamp is a deadline proxy,
			// not a measurement of the DX11 GPU reaching its queue wait.
			float queueMs = 0.0f;
			if (f.calibrationValid) {
				const double startOffsetMs = (double(ticks[0]) - double(f.calibratedGpu)) * 1000.0 / double(gpuFrequency);
				const double submitOffsetMs = (double(f.submitQpc) - double(f.calibratedCpu)) * 1000.0 / double(qpcFrequency);
				queueMs = float(std::max(0.0, startOffsetMs - submitOffsetMs));
			}
			if (!std::isfinite(gpuMs) || !std::isfinite(queueMs))
				return;
			lastGpuMs.store(gpuMs, std::memory_order_relaxed);
			lastQueueMs.store(queueMs, std::memory_order_relaxed);
			// Diagnostics are valid independently of adaptive quality and consumer arrival.
			if (!adaptive || !f.consumerQpc || !f.requestQpc ||
				f.consumerQpc < f.requestQpc || f.submitQpc < f.requestQpc)
				return;
			const double windowMs = double(f.consumerQpc - f.requestQpc) * 1000.0 / double(qpcFrequency);
			const double cpuMs = double(f.submitQpc - f.requestQpc) * 1000.0 / double(qpcFrequency);
			const float available = float(std::max(0.0, windowMs - cpuMs - kBudgetReserveMs)) * previousUtilization;
			lastBudgetMs.store(available, std::memory_order_relaxed);
			if (f.density != density)
				return;
			costs[historyCursor] = gpuMs + queueMs;
			budgets[historyCursor] = available;
			historyCursor = (historyCursor + 1u) % kBudgetHistory;
			historyCount = std::min(historyCount + 1u, uint32_t(kBudgetHistory));
			float cost = 0.0f, target = 0.0f;
			for (uint32_t i = 0; i < historyCount; ++i) {
				cost += costs[i];
				target += budgets[i];
			}
			if (cost > target) {
				headroom = 0;
				if (++overrun >= 2u && density > previousMinimum) {
					--density;
					ResetHistory();
				}
			} else {
				overrun = 0;
				const float ratio = float(density + 1u) / float(density);
				// Conservative estimate: assume all measured work scales with
				// secondary density, plus a 15% upscale reserve.
				if (density < 8u && cost * ratio * ratio * 1.15f < target) {
					if (++headroom >= 30u) {
						++density;
						ResetHistory();
					}
				} else {
					headroom = 0;
				}
			}
		}

		void InitializeConsumerQueries()
		{
			if (!backend.d3d11Device || !backend.d3d11Context)
				return;
			const auto create = [&](D3D11_QUERY type, auto& query) {
				const D3D11_QUERY_DESC desc{ type, 0 };
				return SUCCEEDED(backend.d3d11Device->CreateQuery(&desc, query.put()));
			};
			for (auto& sample : consumerQueries) {
				if (!create(D3D11_QUERY_TIMESTAMP_DISJOINT, sample.disjoint) ||
					!create(D3D11_QUERY_TIMESTAMP, sample.before) ||
					!create(D3D11_QUERY_TIMESTAMP, sample.after)) {
					consumerQueries = {};
					invalidConsumerSamples.fetch_add(1, std::memory_order_relaxed);
					return;
				}
			}
			consumerQueriesAvailable = true;
		}

		void PollConsumerQueries()
		{
			if (!consumerQueriesAvailable)
				return;
			constexpr auto flags = D3D11_ASYNC_GETDATA_DONOTFLUSH;
			auto* context = backend.d3d11Context.get();
			for (auto& sample : consumerQueries) {
				if (!sample.pending)
					continue;
				D3D11_QUERY_DATA_TIMESTAMP_DISJOINT clock{};
				UINT64 before = 0, after = 0;
				const auto clockResult = context->GetData(sample.disjoint.get(), &clock, sizeof(clock), flags);
				if (clockResult == S_FALSE)
					continue;
				const auto beforeResult = context->GetData(sample.before.get(), &before, sizeof(before), flags);
				const auto afterResult = context->GetData(sample.after.get(), &after, sizeof(after), flags);
				if (FAILED(clockResult) || FAILED(beforeResult) || FAILED(afterResult)) {
					// A failed query must not be reused. Timing failure cannot affect rendering.
					consumerQueriesAvailable = false;
					invalidConsumerSamples.fetch_add(1, std::memory_order_relaxed);
					lastConsumerDependencyMs.store(-1.0f, std::memory_order_relaxed);
					lastConsumerReadyAtBind.store(false, std::memory_order_relaxed);
					lastConsumerTimingFrame.store(UINT32_MAX, std::memory_order_relaxed);
					return;
				}
				if (beforeResult == S_FALSE || afterResult == S_FALSE)
					continue;
				sample.pending = false;
				if (clockResult != S_OK || beforeResult != S_OK || afterResult != S_OK ||
					clock.Disjoint || !clock.Frequency || after < before ||
					!sample.waitSucceeded || sample.generation != consumerGeneration) {
					invalidConsumerSamples.fetch_add(1, std::memory_order_relaxed);
					continue;
				}
				const auto ms = float(double(after - before) * 1000.0 / double(clock.Frequency));
				if (!std::isfinite(ms)) {
					invalidConsumerSamples.fetch_add(1, std::memory_order_relaxed);
					continue;
				}
				// Polling order is not necessarily submission order when the ring wraps.
				if (sample.serial > lastConsumerSerial) {
					lastConsumerSerial = sample.serial;
					lastConsumerReadyAtBind.store(sample.readyAtBind, std::memory_order_relaxed);
					lastConsumerDependencyMs.store(ms, std::memory_order_relaxed);
					lastConsumerTimingFrame.store(sample.frame, std::memory_order_relaxed);
				}
			}
		}

		bool WaitForConsumer(const ShadowMaskFrame& frame)
		{
			for (auto& slot : slots)
				if (slot.get() == &frame && slot->timingPending && !slot->consumerQpc)
					slot->consumerQpc = QpcNow();
			auto* context = backend.d3d11Context.get();
			if (!context || !frame.readyFence || !frame.sharedReady)
				return false;
			const auto completed = frame.readyFence->GetCompletedValue();
			if (completed == UINT64_MAX)
				return false;
			const bool readyAtBind = completed >= frame.readyValue;
			ConsumerQuery* query = nullptr;
			if (consumerQueriesAvailable) {
				for (size_t i = 0; i < consumerQueries.size(); ++i) {
					const auto index = (consumerQueryCursor + i) % consumerQueries.size();
					if (!consumerQueries[index].pending) {
						query = &consumerQueries[index];
						consumerQueryCursor = (index + 1) % consumerQueries.size();
						break;
					}
				}
			}
			if (query) {
				query->generation = consumerGeneration;
				query->serial = ++consumerSerial;
				query->frame = frame.frame;
				query->readyAtBind = readyAtBind;
				context->Begin(query->disjoint.get());
				context->End(query->before.get());
			} else {
				droppedConsumerSamples.fetch_add(1, std::memory_order_relaxed);
			}
			// This is the original producer-readiness dependency, not an additional wait.
			const bool succeeded = readyAtBind || SUCCEEDED(context->Wait(frame.sharedReady.get(), frame.sharedValue));
			if (query) {
				context->End(query->after.get());
				context->End(query->disjoint.get());
				query->waitSucceeded = succeeded;
				query->pending = true;
			}
			return succeeded;
		}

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
					throw std::runtime_error("Per-light shadow device changed");
				return;
			}
			backend = requested;
			auto* device = backend.d3d12Device.get();
			if (!device || !backend.commandQueue)
				throw std::runtime_error("Native shadow backend unavailable");
			D3D12_DESCRIPTOR_RANGE traceSrvs[] = {
				{ D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 2, 0, 0 },
				{ D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 5, 4, 0, 1 },
				{ D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 8, 11, 0, 6 }
			};
			D3D12_DESCRIPTOR_RANGE traceUavs{ D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 3, 0, 0, 0 };
			D3D12_DESCRIPTOR_RANGE reconstructSrvs{ D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 3, 0, 0, 0 };
			D3D12_DESCRIPTOR_RANGE reconstructUavs{ D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 0 };
			CD3DX12_ROOT_PARAMETER trace[5];
			trace[0].InitAsShaderResourceView(0);
			trace[1].InitAsShaderResourceView(3);
			trace[2].InitAsDescriptorTable(3, traceSrvs);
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
			ready.Create(device, backend.d3d11Device.get(), "DX12NativeScene::PerLightShadowReady");
			LARGE_INTEGER frequency{};
			if (QueryPerformanceFrequency(&frequency))
				qpcFrequency = uint64_t(frequency.QuadPart);
			if (FAILED(backend.commandQueue->GetTimestampFrequency(&gpuFrequency)))
				gpuFrequency = 0;
			InitializeConsumerQueries();
		}

		std::shared_ptr<const LightResources> PrepareLights(const std::shared_ptr<const NativeLLF::Frame>& inventory)
		{
			if (lights && lights->inventory->revision == inventory->revision && lights->inventory->scope == inventory->scope)
				return lights;
			auto result = std::make_shared<LightResources>();
			auto* device = backend.d3d12Device.get();
			result->inventory = inventory;
			result->emitters = UploadVector(device, inventory->packedEmitters);
			result->flags = UploadVector(device, inventory->shadowRoomFlags);
			result->rooms = UploadVector(device, inventory->shadowRoomIdentities);
			lights = result;
			return result;
		}

		std::shared_ptr<ShadowMaskFrame> Allocate(UINT width, UINT height, UINT words, bool reconstruct)
		{
			auto* device = backend.d3d12Device.get();
			auto frame = std::make_shared<ShadowMaskFrame>();
			frame->width = width;
			frame->height = height;
			frame->words = words;
			frame->reconstruct = reconstruct;
			constexpr auto flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
			const auto localDesc = [&](DXGI_FORMAT format, UINT layers) { return CD3DX12_RESOURCE_DESC::Tex2D(format, width, height, UINT16(layers), 1, 1, 0, flags); };
			const auto sharedDesc = [&](DXGI_FORMAT format, UINT layers) { return CD3DX12_RESOURCE_DESC::Tex2D(format, width, height, UINT16(layers), 1, 1, 0, flags | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS); };
			const auto add = [&](const D3D12_RESOURCE_DESC& desc) {
				D3D12_FEATURE_DATA_FORMAT_SUPPORT support{ desc.Format };
				DX::ThrowIfFailed(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support)));
				if (!(support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE) || !(support.Support1 & D3D12_FORMAT_SUPPORT1_SHADER_LOAD))
					throw std::runtime_error("Per-light shadow format unsupported");
				const auto bytes = device->GetResourceAllocationInfo(0, 1, &desc).SizeInBytes;
				if (!bytes || bytes == UINT64_MAX || frame->allocationBytes > UINT64_MAX - bytes)
					throw std::runtime_error("Per-light shadow allocation invalid");
				frame->allocationBytes += bytes;
			};
			if (reconstruct)
				add(localDesc(DXGI_FORMAT_R32_UINT, words));
			add(localDesc(DXGI_FORMAT_R32G32_UINT, 1));
			add(sharedDesc(DXGI_FORMAT_R32_UINT, words));
			add(sharedDesc(DXGI_FORMAT_R32_FLOAT, 1));
			uint64_t tracked = 0;
			for (const auto& slot : slots)
				if (slot)
					tracked += slot->allocationBytes;
			const auto allowance = budget.Query(device, tracked).effectiveBytes;
			if (tracked > allowance || frame->allocationBytes > allowance - tracked)
				throw std::runtime_error("Per-light shadow allocation exceeds DXGI budget");
			const auto local = [&](DXGI_FORMAT format, UINT layers) {
				const auto heap = CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_DEFAULT);
				const auto desc = localDesc(format, layers);
				winrt::com_ptr<ID3D12Resource> resource;
				DX::ThrowIfFailed(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
					D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(resource.put())));
				return resource;
			};
			const auto shared = [&](DXGI_FORMAT format, UINT layers, const char* name) {
				D3D11_TEXTURE2D_DESC desc{};
				desc.Width = width; desc.Height = height; desc.MipLevels = 1; desc.ArraySize = layers;
				desc.Format = format; desc.SampleDesc.Count = 1; desc.Usage = D3D11_USAGE_DEFAULT;
				desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
				return std::make_unique<WrappedResource>(desc, backend.d3d11Device.get(), device, name);
			};
			if (reconstruct)
				frame->rawMask = local(DXGI_FORMAT_R32_UINT, words);
			frame->identity = local(DXGI_FORMAT_R32G32_UINT, 1);
			frame->mask = shared(DXGI_FORMAT_R32_UINT, words, "DX12NativeScene::PerLightVisibility");
			frame->distance = shared(DXGI_FORMAT_R32_FLOAT, 1, "DX12NativeScene::ReceiverDistance");
			frame->constants = Upload(device, 768);
			D3D12_DESCRIPTOR_HEAP_DESC desc{};
			desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
			desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
			desc.NumDescriptors = kDescriptors;
			DX::ThrowIfFailed(device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(frame->descriptors.put())));
			DX::ThrowIfFailed(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(frame->allocator.put())));
			DX::ThrowIfFailed(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, frame->allocator.get(), nullptr, IID_PPV_ARGS(frame->commands.put())));
			DX::ThrowIfFailed(frame->commands->Close());
			if (gpuFrequency && qpcFrequency) {
				D3D12_QUERY_HEAP_DESC query{};
				query.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
				query.Count = kTimingCount;
				const auto heap = CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_READBACK);
				const auto readbackDesc = CD3DX12_RESOURCE_DESC::Buffer(sizeof(uint64_t) * kTimingCount);
				if (FAILED(device->CreateQueryHeap(&query, IID_PPV_ARGS(frame->timingQueries.put()))) ||
					FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &readbackDesc,
						D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(frame->timingReadback.put())))) {
					frame->timingQueries = nullptr;
					frame->timingReadback = nullptr;
				}
			}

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
				const auto stride = controls.reconstruct && !adaptive ? std::clamp(controls.traceStride, 1u, 3u) : 1u;
				const bool timing = f.timingQueries && f.timingReadback;
				const bool adaptiveDensity = adaptive && timing;
				f.density = adaptiveDensity ? density : 8u;
				f.timingPending = false;
				f.consumerQpc = 0;
				f.calibrationValid = false;
				Constants constants{ camera(controls.camera),
					f.width, f.height, frameNumber, uint32_t(inventory->packedEmitters.size()),
					f.words, stride, f.characters ? 1u : 0u,
					controls.firstPerson ? 1u : 0u, adaptiveDensity ? f.density : 0u, controls.reach, controls.nearExclusionRadius, 0.0f,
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
				const auto& dynamicGeometry = f.characters ? f.characters->receiverGeometry : scene->receiverGeometry;
				dynamicGeometry.Bind(device, Cpu(f, step, 6), step);
				const auto* actors = f.characters ? (f.characters->actorSource ? f.characters->actorSource.get() : f.characters.get()) : nullptr;
				auto* positions = actors && actors->positions ? actors->positions.get() : scene->receiverGeometry.resources[1].get();
				BufferSrv(device, positions, UINT(positions->GetDesc().Width / 12), 12, Cpu(f, step, 11));
				BufferSrv(device, packed->flags.get(), constants.lights, 16, Cpu(f, step, 12));
				BufferSrv(device, packed->rooms.get(), constants.rooms, 16, Cpu(f, step, 13));
				auto* traceOutput = controls.reconstruct ? f.rawMask.get() : f.mask->resource.get();
				TextureUav(device, traceOutput, Cpu(f, step, 14));
				TextureUav(device, f.distance->resource.get(), Cpu(f, step, 15));
				TextureUav(device, f.identity.get(), Cpu(f, step, 16));
				if (controls.reconstruct) {
					TextureSrv(device, f.rawMask.get(), Cpu(f, step, 17));
					TextureSrv(device, f.distance->resource.get(), Cpu(f, step, 18));
					TextureSrv(device, f.identity.get(), Cpu(f, step, 19));
					TextureUav(device, f.mask->resource.get(), Cpu(f, step, 20));
				}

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
				cmd->SetComputeRootDescriptorTable(3, Gpu(f, step, 14));
				cmd->SetComputeRootConstantBufferView(4, f.constants->GetGPUVirtualAddress());
				if (timing)
					cmd->EndQuery(f.timingQueries.get(), D3D12_QUERY_TYPE_TIMESTAMP, 0);
				for (auto* resource : { traceOutput, f.distance->resource.get(), f.identity.get() })
					Transition(cmd, resource, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
				cmd->Dispatch((f.width + 7) / 8, (f.height + 7) / 8, 1);
				if (timing)
					cmd->EndQuery(f.timingQueries.get(), D3D12_QUERY_TYPE_TIMESTAMP, 1);
				if (controls.reconstruct) {
					Transition(cmd, f.mask->resource.get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
					for (auto* resource : { traceOutput, f.distance->resource.get(), f.identity.get() })
						Transition(cmd, resource, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					cmd->SetPipelineState(reconstructionPipeline.get());
					cmd->SetComputeRootSignature(reconstructionRoot.get());
					cmd->SetComputeRootDescriptorTable(0, Gpu(f, step, 17));
					cmd->SetComputeRootDescriptorTable(1, Gpu(f, step, 20));
					cmd->SetComputeRootConstantBufferView(2, f.constants->GetGPUVirtualAddress() + kReconstructionOffset);
					cmd->Dispatch((f.width + 7) / 8, (f.height + 7) / 8, f.words);
					for (auto* resource : { traceOutput, f.distance->resource.get(), f.identity.get() })
						Transition(cmd, resource, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
					Transition(cmd, f.mask->resource.get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
				} else {
					for (auto* resource : { traceOutput, f.distance->resource.get(), f.identity.get() })
						Transition(cmd, resource, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
				}
				if (timing) {
					cmd->EndQuery(f.timingQueries.get(), D3D12_QUERY_TYPE_TIMESTAMP, 2);
					cmd->ResolveQueryData(f.timingQueries.get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, kTimingCount, f.timingReadback.get(), 0);
				}
				DX::ThrowIfFailed(cmd->Close());
				recording = false;

				// Static scene is published only after GPU completion. Character
				// commands and their AS barriers were submitted on this same queue.
				ID3D12CommandList* lists[]{ cmd };
				if (timing) {
					f.calibrationValid = SUCCEEDED(backend.commandQueue->GetClockCalibration(&f.calibratedGpu, &f.calibratedCpu));
					f.submitQpc = QpcNow();
				}
				backend.commandQueue->ExecuteCommandLists(1, lists);
				submitted = true;
				DX::ThrowIfFailed(backend.commandQueue->Signal(f.readyFence.get(), f.readyValue));
				lightCount.store(constants.lights);
				traceStride.store(stride);
				lastDensity.store(f.density, std::memory_order_relaxed);
				f.timingPending = timing;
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
				logger::warn("[DX12NativeScene] Per-light shadow dispatch failed: {}", Util::DescribeCurrentD3DException());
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
	uint32_t ShadowMaskTrace::LastTraceStride() const { return state->traceStride.load(); }
	uint32_t ShadowMaskTrace::LastDensity() const { return state->lastDensity.load(); }
	float ShadowMaskTrace::LastGpuMs() const { return state->lastGpuMs.load(); }
	float ShadowMaskTrace::LastBudgetMs() const { return state->lastBudgetMs.load(); }
	float ShadowMaskTrace::LastQueueMs() const { return state->lastQueueMs.load(); }
	float ShadowMaskTrace::LastConsumerDependencyMs() const { return state->lastConsumerDependencyMs.load(); }
	bool ShadowMaskTrace::LastConsumerReadyAtBind() const { return state->lastConsumerReadyAtBind.load(); }
	uint32_t ShadowMaskTrace::LastConsumerTimingFrame() const { return state->lastConsumerTimingFrame.load(); }
	uint64_t ShadowMaskTrace::InvalidConsumerTimingSamples() const { return state->invalidConsumerSamples.load(); }
	uint64_t ShadowMaskTrace::DroppedConsumerTimingSamples() const { return state->droppedConsumerSamples.load(); }
	bool ShadowMaskTrace::WaitForConsumer(const ShadowMaskFrame& frame) { return state->WaitForConsumer(frame); }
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
		if (!inventory || inventory->scope != scene->scope || inventory->packedEmitters.empty() ||
			inventory->packedEmitters.size() != inventory->shadowRoomFlags.size())
			{ ReportSkipped(Outcome::NoLights); return false; }
		if (!controls.viewportWidth || !controls.viewportHeight)
			{ ReportSkipped(Outcome::NoCamera); return false; }
		auto job = state;
		if (Get(frame))
			return true;
		// The engine render hook owns the complete record/submit/publication
		// sequence. No worker mailbox or promise fence can race consumption.
		const auto requestQpc = QpcNow();
		job->published.store(nullptr, std::memory_order_release);
		try {
			job->Initialize(backend);
			job->ConfigureBudget(controls, scene->scope);
			job->PollConsumerQueries();
			const UINT words = ShadowVisibilityCapacity(ShadowVisibilityCount(uint32_t(inventory->packedEmitters.size()), true));
			for (auto& slot : job->slots) {
				if (!slot || !GpuFenceRetired(slot->readyFence.get(), slot->readyValue))
					continue;
				job->ReadTiming(*slot);
				// GPU inputs are no longer in use once the producer completes.
				// DX11 only retains the output and immutable frame identity.
				slot->characters.reset();
				slot->lightResources.reset();
				if (State::Reusable(slot) && (slot->width != controls.viewportWidth || slot->height != controls.viewportHeight || slot->words != words || slot->reconstruct != controls.reconstruct))
					slot.reset();
			}
			auto it = std::ranges::find_if(job->slots, [&](const auto& slot) {
				return State::Reusable(slot) && slot->width == controls.viewportWidth && slot->height == controls.viewportHeight && slot->words == words && slot->reconstruct == controls.reconstruct;
			});
			if (it == job->slots.end()) {
				it = std::ranges::find_if(job->slots, [](const auto& slot) { return !slot; });
				if (it == job->slots.end()) {
					ReportSkipped(Outcome::NoFreeSlot);
					return false;
				}
				*it = job->Allocate(controls.viewportWidth, controls.viewportHeight, words, controls.reconstruct);
			}
			auto output = *it;
			output->scene = std::move(scene);
			output->inventory = std::move(inventory);
			output->frame = frame;
			output->requestQpc = requestQpc;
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
