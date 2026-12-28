#pragma once

#include "IlluminationPipeline.h"

#include <array>
#include <atomic>
#include <memory>

struct ID3D11Device;
namespace SIE
{
	class CompilationSet;
}

namespace DX12Native::Startup
{
	enum class Stage : uint32_t
	{
		Visibility,
		Clusters,
		Skinning,
		Guides,
		Indirect,
		ShadowFilter,
		Denoise,
		Regeneration,
		Count
	};

	/** @brief Immutable shader state shared across queues and cell transitions. */
	struct Program
	{
		winrt::com_ptr<ID3D12RootSignature> root;
		winrt::com_ptr<ID3D12PipelineState> pipeline, soft;
		IlluminationPipeline rays;
	};

	enum class Phase : uint8_t
	{
		Waiting,
		Compiling,
		Finished,
		Cancelled
	};

	struct Programs
	{
		explicit Programs(bool indirect) : illumination(indirect) {}
		const bool illumination;
		std::atomic<Phase> phase{ Phase::Waiting };
		std::atomic<bool> failed{};
		ID3D11Device* raster = nullptr;
		winrt::com_ptr<ID3D12Device> device;
		std::array<Program, size_t(Stage::Count)> stages;
		std::atomic<uint32_t> completed{};

		uint32_t Count() const { return uint32_t(illumination ? Stage::Count : Stage::Indirect); }

		bool Start()
		{
			auto waiting = Phase::Waiting;
			return phase.compare_exchange_strong(waiting, Phase::Compiling);
		}

		bool HasStage(Stage stage) const
		{
			return completed.load(std::memory_order_acquire) > uint32_t(stage) &&
			       phase.load(std::memory_order_acquire) != Phase::Cancelled;
		}

		/** @brief One continuation owns the batch. Publish its immutable prefix, then yield to pending FXC work. */
		bool Complete(uint32_t index)
		{
			if (phase.load(std::memory_order_acquire) != Phase::Compiling)
				return false;
			completed.store(index + 1, std::memory_order_release);
			if (index + 1 < Count())
				return true;
			auto compiling = Phase::Compiling;
			phase.compare_exchange_strong(compiling, Phase::Finished);
			return false;
		}

		void Cancel()
		{
			auto state = phase.load(std::memory_order_acquire);
			while (state != Phase::Finished && !phase.compare_exchange_weak(state, Phase::Cancelled)) {}
		}
	};

	inline std::atomic<std::shared_ptr<Programs>> published;

	/** @brief Consumers retain their own references until their submission fences retire. */
	inline Program Acquire(ID3D12Device* device, Stage stage)
	{
		const auto set = published.load(std::memory_order_acquire);
		if (!set || !set->HasStage(stage) ||
			!set->stages[size_t(stage)].root || set->device.get() != device)
			return {};
		return set->stages[size_t(stage)];
	}

	using Builder = Program (*)(ID3D12Device*, bool);

	inline Program AcquireOrBuild(ID3D12Device* device, Stage stage, Builder build, bool illumination = false)
	{
		auto program = Acquire(device, stage);
		return program.root ? std::move(program) : build(device, illumination);
	}

	Program BuildVisibility(ID3D12Device* device, bool illumination);
	Program BuildClusters(ID3D12Device* device, bool illumination);
	Program BuildSkinning(ID3D12Device* device, bool illumination);
	Program BuildGuides(ID3D12Device* device, bool illumination);
	Program BuildIndirect(ID3D12Device* device, bool illumination);
	Program BuildShadowFilter(ID3D12Device* device, bool illumination);
	Program BuildDenoise(ID3D12Device* device, bool illumination);
	Program BuildRegeneration(ID3D12Device* device, bool illumination);

	struct Progress
	{
		uint32_t completed = 0, total = 0;
		bool compiling = false, failed = false;
	};

	void Begin(bool illumination);
	void Stop();
	void Cancel();
	void Reload();
	bool Waiting(ID3D11Device* device);
	void Schedule(ID3D11Device* device, SIE::CompilationSet& pool);
	Progress GetProgress();
}
