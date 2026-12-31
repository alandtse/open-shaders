#pragma once

#include "IlluminationPipeline.h"

#include <array>
#include <atomic>
#include <d3d11.h>
#include <memory>

namespace DX12Native::Startup
{
	enum class Stage : uint32_t
	{
		Visibility,
		Clusters,
		Skinning,
		Guides,
		Indirect,
		Direct,
		Recurrent,
		Denoise,
		ShadowFilter,
		Count
	};
	inline constexpr size_t kDirectKernels = 6;
	inline constexpr size_t kRecurrentKernels = 5;

	/** @brief Immutable shader state shared across queues and cell transitions. */
	struct Program
	{
		winrt::com_ptr<ID3D12RootSignature> root;
		winrt::com_ptr<ID3D12PipelineState> pipeline, soft;
		IlluminationPipeline rays;
		std::array<winrt::com_ptr<ID3D12PipelineState>, kDirectKernels> direct;
		std::array<winrt::com_ptr<ID3D12PipelineState>, kRecurrentKernels> recurrent;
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
		winrt::com_ptr<ID3D11Device> raster;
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

		/** @brief End a batch without reviving a cancelled one. */
		void Finish() noexcept
		{
			auto compiling = Phase::Compiling;
			phase.compare_exchange_strong(compiling, Phase::Finished);
		}

		/** @brief One continuation owns the batch. Publish its immutable prefix, then yield to pending FXC work. */
		bool Complete(uint32_t index)
		{
			if (phase.load(std::memory_order_acquire) != Phase::Compiling)
				return false;
			completed.store(index + 1, std::memory_order_release);
			if (index + 1 < Count())
				return true;
			Finish();
			return false;
		}

		void Cancel()
		{
			auto state = phase.load(std::memory_order_acquire);
			while (state != Phase::Finished && !phase.compare_exchange_weak(state, Phase::Cancelled)) {}
		}
	};

	inline std::atomic<std::shared_ptr<Programs>> published;

	/** @brief Defer first use while the illumination warmup owns this stage. */
	inline bool Pending(ID3D12Device* device, Stage stage)
	{
		const auto set = published.load(std::memory_order_acquire);
		if (!device || !set || !set->illumination || set->phase.load(std::memory_order_acquire) != Phase::Compiling)
			return false;
		const auto completed = set->completed.load(std::memory_order_acquire);
		// The first stage publishes the device pointer with its completion count.
		return completed <= uint32_t(stage) && (!completed || set->device.get() == device);
	}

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
	Program BuildRecurrent(ID3D12Device* device, bool illumination);
	Program BuildDirect(ID3D12Device* device, bool illumination);

	/** @brief Publish the active renderer's pipeline work to the shader cache. */
	void Begin(bool illumination);
	/** @brief Detach the renderer and discard pending work. */
	void Stop();
	/** @brief Coalesce watcher notifications until the render thread processes them. */
	void RequestReload();
	/** @brief Start a new batch for the current renderer mode. */
	void Reload();
}
