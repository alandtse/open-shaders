#include "NativePipelineStartup.h"

#include "Globals.h"
#include "GraphicsBackend.h"
#include "ShaderCache.h"
#include "Utils/D3D.h"
#include "Utils/FileSystem.h"
#include "Utils/PerfUtils.h"
#include "Utils/TracyZones.h"
#include "VideoMemoryBudget.h"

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
			Task{ "Native denoise", BuildDenoise }, Task{ "GI regeneration", BuildRegeneration }
		};
		static_assert(tasks.size() == size_t(Stage::Count));
		std::atomic<bool> enabled{};

		bool Current(const std::shared_ptr<Programs>& set)
		{
			return !globals::game::quitGame && set == published.load(std::memory_order_acquire) &&
			       set->phase.load(std::memory_order_acquire) == Phase::Compiling;
		}

		std::optional<int> Compile(const std::shared_ptr<Programs>& set, ID3D11Device* raster)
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
					DX::ThrowIfFailed(raster->QueryInterface(IID_PPV_ARGS(dxgi.put())));
					DX::ThrowIfFailed(dxgi->GetAdapter(adapter.put()));
					DX::ThrowIfFailed(GraphicsBackend::GetSharedDevice(adapter.get(), set->device.put()));
				}
				DX::ThrowIfFailed(set->device->GetDeviceRemovedReason());
				set->stages[index] = task.build(set->device.get(), set->illumination);
			} catch (...) {
				if (!Current(set))
					return {};
				set->failed.store(true, std::memory_order_release);
				logger::error("[DX12] {} pipeline preparation failed: {}", task.name, Util::DescribeCurrentD3DException());
				if (!set->device || FAILED(set->device->GetDeviceRemovedReason())) {
					auto compiling = Phase::Compiling;
					set->phase.compare_exchange_strong(compiling, Phase::Finished);
					return {};
				}
			}
			if (!Current(set))
				return {};
			const auto ms = Util::QpcElapsedUs(start, Util::GetQpcTicks(), Util::GetQpcFrequency()) / 1000.0;
			TracyPlot("DX12.Compilation.TaskMs", ms);
			logger::info("[DX12] Pipeline {}/{} ({}) took {:.1f} ms", index + 1, set->Count(), task.name, ms);
			if (set->Complete(index))
				return INT_MIN;
			return {};
		}
	}

	Program BuildSkinning(ID3D12Device* device, bool)
	{
		constexpr auto kMaxSkinningBytes = 16 * VideoMemoryBudget::kMiB;
		const auto shader = Util::FileHelpers::ReadBoundedBinary(Util::PathHelpers::GetShadersPath() / "DX12NativeScene" / "CharacterSkinning.dxil", kMaxSkinningBytes);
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

	void Begin(bool illumination)
	{
		published.store(std::make_shared<Programs>(illumination), std::memory_order_release);
		enabled.store(true, std::memory_order_release);
	}

	void Stop()
	{
		if (enabled.exchange(false, std::memory_order_acq_rel))
			published.store({}, std::memory_order_release);
	}

	void Cancel()
	{
		if (auto set = published.load(std::memory_order_acquire))
			set->Cancel();
	}

	void Reload()
	{
		auto set = published.load(std::memory_order_acquire);
		if (set)
			published.compare_exchange_strong(set, std::make_shared<Programs>(set->illumination));
	}

	bool Waiting(ID3D11Device* device)
	{
		if (!enabled.load(std::memory_order_acquire) || !device)
			return false;
		const auto set = published.load(std::memory_order_acquire);
		if (!set || set->phase.load(std::memory_order_acquire) == Phase::Cancelled)
			return false;
		if (set->raster && set->raster != device)
			Reload();
		return set->phase.load(std::memory_order_acquire) == Phase::Waiting;
	}

	void Schedule(ID3D11Device* device, SIE::CompilationSet& pool)
	{
		const auto set = published.load(std::memory_order_acquire);
		if (!set || !set->Start())
			return;
		set->raster = device;
		try {
			winrt::com_ptr<ID3D11Device> raster;
			raster.copy_from(device);
			// A continuation goes behind all pending FXC work and reuses the shared dispatch budget.
			pool.EnqueueAux(INT_MIN, [weak = std::weak_ptr(set), raster]() -> std::optional<int> {
				if (const auto current = weak.lock())
					return Compile(current, raster.get());
				return {};
			});
			logger::info("[DX12] FXC drained. Preparing {} native pipelines", set->Count());
		} catch (...) {
			set->failed.store(true, std::memory_order_release);
			set->phase.store(Phase::Finished, std::memory_order_release);
			logger::error("[DX12] Unable to schedule native pipeline preparation");
		}
	}

	Progress GetProgress()
	{
		if (!enabled.load(std::memory_order_acquire))
			return {};
		const auto set = published.load(std::memory_order_acquire);
		if (!set)
			return {};
		return { set->completed.load(std::memory_order_acquire), set->Count(),
			set->phase.load(std::memory_order_acquire) == Phase::Compiling, set->failed.load(std::memory_order_acquire) };
	}
}
