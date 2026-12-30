#include "NativePipelineStartup.h"

#include "Globals.h"
#include "GraphicsBackend.h"
#include "NativeShaders.h"
#include "ShaderCache.h"
#include "Utils/D3D.h"
#include "Utils/PerfUtils.h"
#include "Utils/TracyZones.h"

#include <directx/d3dx12.h>

namespace DX12Native::Startup
{
	namespace
	{
		struct Task
		{
			const char* name;
			Builder build;
		};

		constexpr std::array tasks{
			Task{ "Visibility", BuildVisibility }, Task{ "Clusters", BuildClusters },
			Task{ "Skinning", BuildSkinning }, Task{ "Static guides", BuildGuides },
			Task{ "Indirect", BuildIndirect }, Task{ "Shadow filter", BuildShadowFilter },
			Task{ "Spatial fallback", BuildDenoise }, Task{ "Native reconstruction", BuildRecurrent },
			Task{ "Direct light", BuildDirect }
		};
		static_assert(tasks.size() == size_t(Stage::Count));
		std::atomic<bool> pendingReload{};

		bool Current(const std::shared_ptr<Programs>& set)
		{
			return !globals::game::quitGame && set == published.load(std::memory_order_acquire) &&
			       set->phase.load(std::memory_order_acquire) == Phase::Compiling;
		}

		void ReportFailure(Programs& set, const char* operation) noexcept
		{
			set.failed.store(true, std::memory_order_release);
			try {
				logger::error("[DX12] Native pipeline preparation failed ({}): {}", operation, Util::DescribeCurrentD3DException());
			} catch (...) {}
		}

		std::optional<int> Compile(const std::shared_ptr<Programs>& set)
		{
			ZoneScopedN("DX12::CompileNativePipeline");
			if (!Current(set))
				return {};
			const auto index = set->completed.load(std::memory_order_acquire);
			const auto& task = tasks[index];
			const auto start = Util::GetQpcTicks();
			try {
				if (index == 0) {
					winrt::com_ptr<IDXGIDevice> dxgi;
					winrt::com_ptr<IDXGIAdapter> adapter;
					DX::ThrowIfFailed(set->raster->QueryInterface(IID_PPV_ARGS(dxgi.put())));
					DX::ThrowIfFailed(dxgi->GetAdapter(adapter.put()));
					DX::ThrowIfFailed(GraphicsBackend::GetSharedDevice(adapter.get(), set->device.put()));
				}
				DX::ThrowIfFailed(set->device->GetDeviceRemovedReason());
				set->stages[index] = task.build(set->device.get(), set->illumination);
				if (!Current(set))
					return {};
				const auto ms = Util::QpcElapsedUs(start, Util::GetQpcTicks(), Util::GetQpcFrequency()) / 1000.0;
				TracyPlot("DX12.Compilation.TaskMs", ms);
				logger::debug("[DX12] Pipeline {}/{} ({}) took {:.1f} ms", index + 1, set->Count(), task.name, ms);
			} catch (...) {
				if (!Current(set))
					return {};
				if ((set->illumination && (index == uint32_t(Stage::Guides) || index == uint32_t(Stage::ShadowFilter))) ||
					index == uint32_t(Stage::Recurrent) || index == uint32_t(Stage::Denoise) || index == uint32_t(Stage::Direct)) {
					logger::warn("[DX12] Optional pipeline {} unavailable during warmup ({}). Will retry on use.", task.name, Util::DescribeCurrentD3DException());
				} else {
					ReportFailure(*set, task.name);
				}
				if (!set->device || FAILED(set->device->GetDeviceRemovedReason())) {
					set->Finish();
					return {};
				}
			}
			if (Current(set) && set->Complete(index))
				return INT_MIN;
			return {};
		}
	}

	Program BuildSkinning(ID3D12Device* device, bool)
	{
		const auto shader = Shaders::kSkinning.Read();
		CD3DX12_ROOT_PARAMETER params[4];
		params[0].InitAsShaderResourceView(0);
		params[1].InitAsShaderResourceView(1);
		params[2].InitAsUnorderedAccessView(0);
		params[3].InitAsConstants(1, 0);
		const CD3DX12_ROOT_SIGNATURE_DESC desc(4, params);
		winrt::com_ptr<ID3DBlob> blob, errors;
		winrt::com_ptr<ID3D12RootSignature> newRoot;
		winrt::com_ptr<ID3D12PipelineState> newPipeline;
		DX::ThrowIfFailed(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, blob.put(), errors.put()));
		DX::ThrowIfFailed(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(newRoot.put())));
		newRoot->SetName(L"NativeLLF::CharacterRoot");
		D3D12_COMPUTE_PIPELINE_STATE_DESC pso{};
		pso.pRootSignature = newRoot.get();
		pso.CS = { shader.data(), shader.size() };
		DX::ThrowIfFailed(device->CreateComputePipelineState(&pso, IID_PPV_ARGS(newPipeline.put())));
		newPipeline->SetName(L"NativeLLF::CharacterPipeline");
		return { std::move(newRoot), std::move(newPipeline) };
	}

	void Stop()
	{
		SIE::ShaderCache::SetPipelineCompiler(nullptr);
		published.store({}, std::memory_order_release);
	}

	static void Cancel()
	{
		if (auto set = published.load(std::memory_order_acquire))
			set->Cancel();
	}

	void RequestReload()
	{
		pendingReload.store(true, std::memory_order_release);
	}

	void Reload()
	{
		pendingReload.store(false, std::memory_order_release);
		auto set = published.load(std::memory_order_acquire);
		if (!set)
			return;
		try {
			auto next = std::make_shared<Programs>(set->illumination);
			published.compare_exchange_strong(set, std::move(next));
		} catch (...) {
			ReportFailure(*set, "reload");
			set->phase.store(Phase::Cancelled, std::memory_order_release);
		}
	}

	static bool Waiting(ID3D11Device* device)
	{
		if (!device)
			return false;
		if (pendingReload.load(std::memory_order_acquire))
			Reload();
		const auto set = published.load(std::memory_order_acquire);
		if (!set || set->phase.load(std::memory_order_acquire) == Phase::Cancelled)
			return false;
		if (set->raster && set->raster.get() != device) {
			Reload();
			return false;
		}
		return set->phase.load(std::memory_order_acquire) == Phase::Waiting;
	}

	static void Schedule(ID3D11Device* device, SIE::CompilationSet& pool)
	{
		const auto set = published.load(std::memory_order_acquire);
		if (!device || !set || !set->Start())
			return;
		set->raster.copy_from(device);
		try {
			logger::info("[DX12] FXC drained. Preparing {} native pipelines", set->Count());
			// A continuation goes behind all pending FXC work and reuses the shared dispatch budget.
			pool.EnqueueAux(INT_MIN, [weak = std::weak_ptr(set)]() -> std::optional<int> {
				if (const auto current = weak.lock())
					return Compile(current);
				return {};
			});
		} catch (...) {
			ReportFailure(*set, "scheduling");
			set->Finish();
		}
	}

	static SIE::PipelineProgress GetProgress()
	{
		const auto set = published.load(std::memory_order_acquire);
		if (!set)
			return {};
		return { set->completed.load(std::memory_order_acquire), set->Count(),
			set->phase.load(std::memory_order_acquire) == Phase::Compiling, set->failed.load(std::memory_order_acquire) };
	}

	void Begin(bool illumination)
	{
		static constexpr SIE::PipelineCompiler compiler{ Waiting, Schedule, Cancel, Stop, GetProgress };
		published.store(std::make_shared<Programs>(illumination), std::memory_order_release);
		SIE::ShaderCache::SetPipelineCompiler(&compiler);
	}
}
