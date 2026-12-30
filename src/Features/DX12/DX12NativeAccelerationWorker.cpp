#include "DX12NativeAcceleration.h"

#include "DX12Control.h"
#include "DX12GpuRetirement.h"
#include "DX12TaskScheduler.h"
#include "Globals.h"
#include "NativeResourceUpload.h"
#include "Utils/Logging.h"
#include "Utils/TracyZones.h"

#include <algorithm>
#include <limits>
#include <utility>

namespace DX12Native
{
	struct AccelerationWorker::State
	{
		std::mutex mutex;
		std::shared_ptr<const DX12::Grid> pending;
		std::shared_ptr<DX12::TaskScheduler> scheduler;
		std::atomic<std::shared_ptr<const TopLevel>> published{};
		std::atomic<bool> staged{ false };
		std::atomic<uint64_t> budgetDeferredRevision{ UINT64_MAX };
		winrt::com_ptr<ID3D11Device> device;
		winrt::com_ptr<ID3D11DeviceContext> context;
		uint64_t epoch = 0;
		uint64_t resetSerial = 0;
		uint64_t lastRevision = std::numeric_limits<uint64_t>::max();
		uint32_t lastScope = 0;
		bool scheduled = false;
		bool illumination = false;
		bool closing = false;
		bool needsAdvance = false;
		winrt::com_ptr<ID3D12Fence> waitFence;
		uint64_t waitValue = 0;
		bool waitRegistered = false;
		bool waitReady = false;
		std::string failure;

		// Accessed only by the single admitted task, never the render thread.
		std::unique_ptr<AccelerationScene> acceleration;
		std::shared_ptr<const SceneInputs> inputs;
		uint64_t processedEpoch = 0;
		uint64_t processedResetSerial = 0;
	};

	AccelerationWorker::AccelerationWorker() = default;

	AccelerationWorker::~AccelerationWorker()
	{
		Stop();
	}

	bool AccelerationWorker::Start(ID3D11Device* a_device, ID3D11DeviceContext* a_context)
	{
		if (!a_device || !a_context)
			return false;
		if (!state.load(std::memory_order_acquire)) {
			auto scheduler = DX12::GetTaskScheduler();
			if (!scheduler)
				return false;
			auto next = std::make_shared<State>();
			next->illumination = globals::features::dx12Control.ExecutesRaytracedIllumination();
			next->scheduler = std::move(scheduler);
			next->device.copy_from(a_device);
			next->context.copy_from(a_context);
			state.store(std::move(next), std::memory_order_release);
		}
		return true;
	}

	void AccelerationWorker::Request(std::shared_ptr<const DX12::Grid> a_grid)
	{
		RequestImpl(std::move(a_grid), false);
	}

	void AccelerationWorker::RequestStaged(std::shared_ptr<const DX12::Grid> a_grid)
	{
		RequestImpl(std::move(a_grid), true);
	}

	void AccelerationWorker::RequestImpl(std::shared_ptr<const DX12::Grid> a_grid, bool staged)
	{
		auto current = state.load(std::memory_order_acquire);
		if (!current || !a_grid || !a_grid->requested.front().scope)
			return;
		const uint32_t scope = a_grid->requested.front().scope;
		{
			std::scoped_lock lock(current->mutex);
			if (current->closing)
				return;
			const bool wasStaged = current->staged.load(std::memory_order_acquire);
			if (staged)
				current->staged.store(true, std::memory_order_release);
			if (current->lastScope != scope || current->lastRevision != a_grid->geometryRevision) {
				// A scene staged for this scope stays usable after arrival until its successor is built.
				if ((staged && !wasStaged) || (current->lastScope && current->lastScope != scope))
					current->published.store(nullptr, std::memory_order_release);
				current->lastScope = scope;
				current->lastRevision = a_grid->geometryRevision;
				current->budgetDeferredRevision.store(UINT64_MAX, std::memory_order_release);
				current->pending = std::move(a_grid);
				++current->epoch;
			}
			if (!staged)
				current->staged.store(false, std::memory_order_release);
		}
		TrySchedule(current);
	}

	void AccelerationWorker::Reset()
	{
		auto current = state.load(std::memory_order_acquire);
		if (!current)
			return;
		{
			std::scoped_lock lock(current->mutex);
			current->lastScope = 0;
			current->budgetDeferredRevision.store(UINT64_MAX, std::memory_order_release);
			current->lastRevision = std::numeric_limits<uint64_t>::max();
			current->pending.reset();
			current->published.store(nullptr, std::memory_order_release);
			current->staged.store(false, std::memory_order_release);
			current->failure.clear();
			++current->resetSerial;
			++current->epoch;
		}
		TrySchedule(current);
	}

	void AccelerationWorker::Stop()
	{
		auto current = state.exchange(nullptr, std::memory_order_acq_rel);
		if (!current)
			return;
		std::scoped_lock lock(current->mutex);
		current->closing = true;
		current->pending.reset();
		current->published.store(nullptr, std::memory_order_release);
		++current->epoch;
	}

	std::shared_ptr<const TopLevel> AccelerationWorker::GetScene() const
	{
		auto current = state.load(std::memory_order_acquire);
		return current && !current->staged.load(std::memory_order_acquire) ? current->published.load(std::memory_order_acquire) : nullptr;
	}

	bool AccelerationWorker::WholeCellBudgetDeferred(uint64_t revision) const
	{
		const auto current = state.load(std::memory_order_acquire);
		return current && current->budgetDeferredRevision.load(std::memory_order_acquire) == revision;
	}

	void AccelerationWorker::TrySchedule(const std::shared_ptr<State>& a_state)
	{
		std::scoped_lock lock(a_state->mutex);
		if (a_state->closing || a_state->scheduled || !a_state->failure.empty() || !a_state->scheduler)
			return;

		const bool changed = a_state->epoch != a_state->processedEpoch;
		const bool ready = a_state->needsAdvance &&
		                   (!a_state->waitFence || a_state->waitReady ||
							   (!a_state->waitRegistered && GpuFenceRetired(a_state->waitFence.get(), a_state->waitValue)));
		if (!changed && !ready)
			return;

		a_state->scheduled = true;
		try {
			if (a_state->scheduler->TrySubmit(DX12::TaskLane::Acceleration, [retained = a_state] { RunStep(retained); }))
				return;
		} catch (...) {}
		a_state->scheduled = false;
	}

	void AccelerationWorker::RunStep(std::shared_ptr<State> a_state)
	{
		ZoneScopedN("DX12::Acceleration::Task");
		uint64_t epoch = 0;
		uint64_t resetSerial = 0;
		bool changed = false;
		bool reset = false;
		bool retry = false;
		std::shared_ptr<const DX12::Grid> next;
		std::shared_ptr<const TopLevel> completed;
		winrt::com_ptr<ID3D12Fence> waitFence;
		uint64_t waitValue = 0;
		bool needsAdvance = false;
		uint64_t deferredRevision = UINT64_MAX;
		std::string failure;

		try {
			{
				std::scoped_lock lock(a_state->mutex);
				if (a_state->closing || globals::game::quitGame) {
					a_state->scheduler->RecordCancellation(DX12::TaskLane::Acceleration);
					a_state->scheduled = false;
					return;
				}
				epoch = a_state->epoch;
				resetSerial = a_state->resetSerial;
				changed = epoch != a_state->processedEpoch;
				reset = resetSerial != a_state->processedResetSerial;
				a_state->waitReady = false;
				if (changed)
					next = std::exchange(a_state->pending, nullptr);
			}

			if (reset) {
				a_state->inputs.reset();
				if (a_state->acceleration && !a_state->acceleration->Failure().empty())
					a_state->acceleration.reset();
				else if (a_state->acceleration)
					a_state->acceleration->Reset();
			}
			if (changed) {
				ZoneScopedN("DX12::Acceleration::CollectInputs");
				a_state->inputs = next ? CollectSceneInputs(next) : nullptr;
			}

			if (!a_state->acceleration && a_state->inputs) {
				auto backend = GraphicsBackend::Create(a_state->device.get(), a_state->context.get(), failure);
				auto acceleration = std::make_unique<AccelerationScene>();
				if (!backend || !acceleration->Initialize(*backend)) {
					if (failure.empty())
						failure = acceleration->Failure();
					if (failure.empty())
						failure = "Native acceleration initialization unavailable";
				} else {
					acceleration->illumination = a_state->illumination;
					a_state->acceleration = std::move(acceleration);
				}
			}
			if (a_state->acceleration && failure.empty()) {
				auto& acceleration = *a_state->acceleration;
				acceleration.Advance(a_state->inputs);
				completed = acceleration.GetScene();
				if (acceleration.BudgetDeferred() && a_state->inputs && a_state->inputs->residency && a_state->inputs->residency->wholeCell &&
					acceleration.target && acceleration.target->residency == a_state->inputs->residency &&
					!(completed && completed->inputs->residency == a_state->inputs->residency && a_state->inputs->illuminationOnly) &&
					!acceleration.CanRetryCore(*a_state->inputs))
					deferredRevision = a_state->inputs->residency->illuminationBaseRevision ?
					                       a_state->inputs->residency->illuminationBaseRevision :
					                       a_state->inputs->geometryRevision;
				failure = acceleration.Failure();
				needsAdvance = (a_state->inputs && !a_state->inputs->geometry.empty() && (!completed || completed->geometryRevision != a_state->inputs->geometryRevision)) ||
				               acceleration.HasPendingBuilds();
				for (const auto& build : acceleration.builds) {
					if (build.fence && build.fence != UINT64_MAX && (!waitValue || build.fence < waitValue))
						waitValue = build.fence;
				}
				if (waitValue)
					waitFence = acceleration.completion;
			}
		} catch (const std::exception& error) {
			retry = Util::CaughtOutOfMemory();
			if (!retry)
				Util::StoreFailure(failure, error.what());
		} catch (...) {
			Util::StoreFailure(failure, "Unknown native acceleration task failure");
		}

		std::unique_lock lock(a_state->mutex);
		if (!retry || !changed)
			a_state->processedEpoch = epoch;
		else if (epoch == a_state->epoch)
			a_state->pending = std::move(next);
		a_state->processedResetSerial = resetSerial;
		a_state->needsAdvance = needsAdvance || retry;
		const bool newWait = a_state->waitFence.get() != waitFence.get() || a_state->waitValue != waitValue;
		a_state->waitFence = std::move(waitFence);
		a_state->waitValue = waitValue;
		if (newWait) {
			a_state->waitRegistered = false;
			a_state->waitReady = false;
		}
		const bool latest = epoch == a_state->epoch;
		const bool empty = !a_state->inputs || a_state->inputs->geometry.empty();
		if (!a_state->closing && latest) {
			a_state->budgetDeferredRevision.store(deferredRevision, std::memory_order_release);
			if (!failure.empty()) {
				a_state->failure = std::move(failure);
				logger::error("DX12 acceleration task failed: {}", a_state->failure);
			}
			if (!a_state->failure.empty() || (a_state->inputs && empty))
				a_state->published.store(nullptr, std::memory_order_release);
		}
		// A newer request for the same cell does not make a finished scene useless.
		if (!a_state->closing && !empty && a_state->failure.empty() && resetSerial == a_state->resetSerial && completed &&
			completed->scope == a_state->lastScope && completed != a_state->published.load(std::memory_order_acquire)) {
			a_state->published.store(std::move(completed), std::memory_order_release);
			a_state->scheduler->RecordPublication(DX12::TaskLane::Acceleration);
		} else if (a_state->closing || !latest) {
			a_state->scheduler->RecordCancellation(DX12::TaskLane::Acceleration);
		}
		a_state->scheduled = false;
		if (!a_state->closing && a_state->failure.empty() && a_state->waitFence &&
			!a_state->waitRegistered && !a_state->waitReady) {
			const auto dependency = FencePoint(a_state->waitFence.get(), a_state->waitValue);
			if (GpuFenceRetired(dependency.fence.get(), dependency.value)) {
				a_state->waitReady = true;
			} else {
				const std::weak_ptr<State> weak = a_state;
				auto* fence = dependency.fence.get();
				const auto value = dependency.value;
				try {
					a_state->waitRegistered = NotifyOnFence(dependency, [weak, fence, value] {
						if (auto current = weak.lock()) {
							{
								std::scoped_lock lock(current->mutex);
								if (current->closing || current->waitFence.get() != fence || current->waitValue != value)
									return;
								current->waitReady = true;
							}
							TrySchedule(current);
						}
					});
				} catch (...) {
					a_state->waitRegistered = false;
				}
			}
		}
		const bool reschedule = !retry && !a_state->closing && a_state->failure.empty() &&
		                        (a_state->epoch != a_state->processedEpoch || (a_state->needsAdvance && a_state->waitReady));
		lock.unlock();
		if (reschedule)
			TrySchedule(a_state);
	}
}
