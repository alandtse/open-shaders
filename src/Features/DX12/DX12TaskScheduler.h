#pragma once

#include "DX12EngineRequests.h"
#include "AdaptiveWorkloadBudget.h"
#include "SceneCapturePolicy.h"

#include <BS_thread_pool.hpp>
#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <utility>

namespace DX12
{
	// Separate DX12 pool size is half the logical processors, rounded up; no CPU affinity.
	constexpr unsigned TaskWorkerCount(unsigned logicalProcessors)
	{
		return std::max(1u, unsigned((uint64_t(logicalProcessors) + 1u) / 2u));
	}

	enum class TaskLane : size_t
	{
		Acceleration,
		Clusters,
		Grouping,
		RuntimeGeometry,
		SceneDecode,
		SceneModel,
		ScenePrepare,
		LightCollection,
		StaticGuide,
		SurfaceVisibility,
		AlphaBake,
		CharacterPrepare,
		Count
	};

	inline constexpr size_t kTaskLaneCount = static_cast<size_t>(TaskLane::Count);
	inline constexpr std::array<const char*, kTaskLaneCount> kTaskLaneNames{
		"Acceleration", "Clusters", "Grouping", "RuntimeGeometry", "SceneDecode", "SceneModel", "ScenePrepare", "LightCollection", "StaticGuide", "SurfaceVisibility", "AlphaBake", "CharacterPrepare"
	};

	// Engine resources and the single character publication producer are serialized; ordinary geometry conversion remains parallel.
	constexpr unsigned TaskLaneLimit(TaskLane lane, unsigned capacity)
	{
		return lane == TaskLane::SceneModel || lane == TaskLane::AlphaBake || lane == TaskLane::CharacterPrepare ? 1u : capacity;
	}

	// Reserve native worker headroom for frame-critical producers without changing shadow admission or the physical pool.
	constexpr bool IsBackgroundTask(TaskLane lane)
	{
		return lane == TaskLane::SceneDecode || lane == TaskLane::SceneModel || lane == TaskLane::ScenePrepare ||
			lane == TaskLane::StaticGuide || lane == TaskLane::AlphaBake;
	}

	constexpr unsigned BackgroundTaskLimit(unsigned capacity, bool loading, double engineCpu, bool compiling, bool overdrive)
	{
		capacity = std::max(1u, capacity);
		if (overdrive)
			return capacity;
		if (compiling)
			return std::max(1u, capacity / 4u);
		if (engineCpu >= 0.9 || (!loading && capacity <= 4u))
			return std::max(1u, capacity / 2u);
		return capacity;
	}

	constexpr size_t TaskLaneQueueLimit(TaskLane lane, unsigned capacity = 1u)
	{
		switch (lane) {
		case TaskLane::CharacterPrepare: return 2;
		case TaskLane::SceneDecode: return 128;
		case TaskLane::RuntimeGeometry: return size_t(std::max(1u, capacity)) * 4u;
		case TaskLane::SceneModel:
		case TaskLane::ScenePrepare:
		case TaskLane::LightCollection:
		case TaskLane::Grouping: return 64;
		default: return 8;
		}
	}

	struct TaskLaneStats
	{
		uint64_t submitted = 0, completed = 0, rejected = 0, failed = 0;
		uint64_t publications = 0, canceled = 0;
		int64_t lastPublicationTick = 0;
		double publicationAgeUs = 0;
		unsigned active = 0;
		size_t pending = 0;
		double lastQueueUs = 0, lastExecutionUs = 0, totalExecutionUs = 0;
	};

	struct TaskPoolStats
	{
		unsigned capacity = 0, active = 0, peakActive = 0;
		bool accepting = false;
		std::array<TaskLaneStats, kTaskLaneCount> lanes{};
		bool loading = false, shaderCompiling = false;
		double engineCpuFraction = 0, captureEmaUs = 0;
		EngineRequestStats engineRequests;
		unsigned backgroundLimit = 0, backgroundActive = 0;
	};

	// Lane-bounded scheduler; workers never wait on children or GPU fences.
	class TaskScheduler
	{
	public:
		using Task = std::function<void()>;
		using Clock = int64_t (*)();
		using WorkerHook = void (*)(TaskLane, bool);
		using ErrorHook = void (*)(TaskLane);
		using SampleHook = void (*)(TaskLane, double, double, unsigned);

		explicit TaskScheduler(unsigned workers, Clock clock = DefaultClock,
			int64_t frequency = 1'000'000'000, WorkerHook workerHook = nullptr,
			ErrorHook errorHook = nullptr, SampleHook sampleHook = nullptr) :
			capacity(std::max(1u, workers)), tick(clock), ticksPerSecond(frequency),
			onWorker(workerHook), onError(errorHook), onSample(sampleHook),
			pool(std::make_unique<BS::thread_pool<>>(capacity))
		{}

		~TaskScheduler() { Close(); }
		TaskScheduler(const TaskScheduler&) = delete;
		TaskScheduler& operator=(const TaskScheduler&) = delete;

		unsigned Capacity() const { return capacity; }
		EngineRequestQueue<>& EngineRequests() { return engineRequests; }

		bool TrySubmit(TaskLane lane, Task task)
		{
			if (!task || lane >= TaskLane::Count)
				return false;
			const auto i = static_cast<size_t>(lane);
			std::scoped_lock lock(mutex);
			auto& queue = pending[i];
			auto& stats = counters[i];
			if (!accepting || queue.size() >= TaskLaneQueueLimit(lane, capacity)) {
				++stats.rejected;
				return false;
			}
			try {
				queue.push_back({ std::move(task), tick() });
			} catch (...) {
				++stats.rejected;
				return false;
			}
			// Start at most one runner per submission. An existing runner takes another ready task after completion, including fence continuations.
			if (runners < capacity && HasRunnableLocked()) {
				++runners;
				try {
					pool->detach_task([this] { Run(); });
				} catch (...) {
					--runners;
					if (!runners) {
						queue.pop_back();
						++stats.rejected;
						return false;
					}
				}
			}
			++stats.submitted;
			return true;
		}

		// Loading changes priority, not the physical worker budget. Both priority schedules contain every lane, preventing starvation.
		void SetLoading(bool value)
		{
			std::scoped_lock lock(mutex);
			loading = value;
		}

		unsigned SetPressure(double engineCpu, bool compiling, bool overdriveMode = false)
		{
			std::scoped_lock lock(mutex);
			engineCpuFraction = std::clamp(engineCpu, 0.0, 1.0);
			shaderCompiling = compiling;
			overdrive = overdriveMode;
			return BackgroundLimitLocked();
		}

		void RecordEngineCapture(double us)
		{
			if (!(us > 0))
				return;
			std::scoped_lock lock(mutex);
			captureEmaUs = captureEmaUs > 0 ? 0.8 * captureEmaUs + 0.2 * us : us;
			captureTotalUs += us;
		}

		void AdvanceAdaptiveBudget(uint32_t frame, bool isLoading)
		{
			std::scoped_lock lock(mutex);
			if (!accepting)
				return;
			const auto now = tick();
			if (budgetWindowStarted && frame == budgetFrame && (!isLoading || Elapsed(budgetTick, now) < 16'000.0))
				return;
			double total = 0;
			for (const auto& stats : counters)
				total += stats.totalExecutionUs;
			const auto state = WorkloadBudget().Advance((captureTotalUs - lastCaptureTotalUs) / 1000.0, (total - lastWorkerTotalUs) / 1000.0, isLoading);
			lastCaptureTotalUs = captureTotalUs;
			lastWorkerTotalUs = total;
			budgetWindowStarted = true;
			budgetFrame = frame;
			budgetTick = now;
			adaptiveEnabled = state.settings.enabled;
			adaptiveScale = std::min(state.cpuScale, state.gpuScale);
			adaptiveCaptureUs = state.settings.cpuMs * 1000.0 * state.cpuScale * (isLoading ? 2.0 : 1.0);
			adaptiveWorkUs = std::max(0.0, adaptiveCaptureUs - state.captureMs * 1000.0) * state.gpuScale;
			admittedUs = 0;
			if (runners < capacity && HasRunnableLocked()) {
				++runners;
				try { pool->detach_task([this] { Run(); }); } catch (...) { --runners; }
			}
		}

		double CaptureBudgetUs(double requestedUs) const
		{
			std::scoped_lock lock(mutex);
			return CaptureBudgetLocked(requestedUs);
		}

		unsigned CaptureAllowance(bool isLoading, double sliceUs) const
		{
			std::scoped_lock lock(mutex);
			if (!isLoading)
				return 1;
			const double budget = CaptureBudgetLocked(sliceUs);
			return captureEmaUs > 0 ? unsigned(std::clamp(budget / captureEmaUs, 1.0, double(capacity))) : capacity;
		}

		void RecordPublication(TaskLane lane)
		{
			std::scoped_lock lock(mutex);
			auto& stats = counters[static_cast<size_t>(lane)];
			++stats.publications;
			stats.lastPublicationTick = tick();
		}

		void RecordCancellation(TaskLane lane)
		{
			std::scoped_lock lock(mutex);
			++counters[static_cast<size_t>(lane)].canceled;
		}

		TaskPoolStats Snapshot() const
		{
			std::scoped_lock lock(mutex);
			TaskPoolStats result{ capacity, active, peakActive, accepting, counters };
			result.loading = loading;
			result.shaderCompiling = shaderCompiling;
			result.engineCpuFraction = engineCpuFraction;
			result.captureEmaUs = captureEmaUs;
			result.engineRequests = engineRequests.Snapshot();
			result.backgroundLimit = BackgroundLimitLocked();
			result.backgroundActive = backgroundActive;
			const auto now = tick();
			for (size_t i = 0; i < kTaskLaneCount; ++i) {
				result.lanes[i].pending = pending[i].size();
				result.lanes[i].publicationAgeUs = Elapsed(result.lanes[i].lastPublicationTick, now);
			}
			return result;
		}

		// Only the owner closes the executor after generation invalidation, draining accepted closures for cleanup.
		void Close()
		{
			std::scoped_lock closing(closeMutex);
			bool drainInline = false;
			{
				std::scoped_lock lock(mutex);
				accepting = false;
				if (pool && !runners && HasRunnableLocked()) {
					++runners;
					try { pool->detach_task([this] { Run(); }); } catch (...) { drainInline = true; }
				}
			}
			if (drainInline)
				Run();
			if (pool) {
				pool->wait();
				pool.reset();
			}
		}

	private:
		struct Entry
		{
			Task task;
			int64_t queued = 0;
		};

		static int64_t DefaultClock()
		{
			return std::chrono::duration_cast<std::chrono::nanoseconds>(
				std::chrono::steady_clock::now().time_since_epoch()).count();
		}

		double Elapsed(int64_t start, int64_t end) const
		{
			return start > 0 && end >= start && ticksPerSecond > 0 ?
				double(end - start) * 1'000'000.0 / double(ticksPerSecond) : 0.0;
		}

		unsigned BackgroundLimitLocked() const
		{
			const auto limit = BackgroundTaskLimit(capacity, loading, engineCpuFraction, shaderCompiling, overdrive);
			return accepting && adaptiveEnabled ? std::max(1u, unsigned(std::ceil(limit * adaptiveScale))) : limit;
		}

		double CaptureBudgetLocked(double requestedUs) const
		{
			const auto budget = EngineCaptureBudget(requestedUs, engineCpuFraction, shaderCompiling);
			return adaptiveEnabled ? std::min(budget, adaptiveCaptureUs) : budget;
		}

		bool RunnableLocked(TaskLane lane) const
		{
			const auto i = static_cast<size_t>(lane);
			return !pending[i].empty() && counters[i].active < TaskLaneLimit(lane, capacity) &&
				(!IsBackgroundTask(lane) || (backgroundActive < BackgroundLimitLocked() &&
					(!accepting || !adaptiveEnabled || admittedUs == 0 || admittedUs + std::max(100.0, predictedUs[i]) <= adaptiveWorkUs)));
		}

		bool HasRunnableLocked() const
		{
			for (size_t i = 0; i < kTaskLaneCount; ++i)
				if (RunnableLocked(static_cast<TaskLane>(i)))
					return true;
			return false;
		}

		TaskLane SelectLocked()
		{
			using L = TaskLane;
			// Use relative deadlines and FIFO within urgency classes; aging prevents starvation without preemption.
			const bool interactive = !loading || engineCpuFraction >= 0.9 || shaderCompiling;
			if (interactive) {
				constexpr std::array<double, kTaskLaneCount> deadlineUs{
					4000, 8000, 2500, 6000, 24000, 24000, 24000, 1500, 10000, 500, 48000, 1000 };
				const auto now = tick();
				L best = L::Count;
				double bestSlack = 0.0;
				for (size_t i = 0; i < kTaskLaneCount; ++i) {
					const auto lane = static_cast<L>(i);
					if (!RunnableLocked(lane))
						continue;
					const double slack = deadlineUs[i] - Elapsed(pending[i].front().queued, now);
					if (best == L::Count || slack < bestSlack) {
						best = lane;
						bestSlack = slack;
					}
				}
				return best;
			}
			// Weighted round robin: latency-sensitive lighting during gameplay, residency work during loads. Every eligible lane gets service.
			constexpr std::array gameplay{ L::SurfaceVisibility, L::LightCollection, L::Grouping, L::Acceleration,
				L::Clusters, L::RuntimeGeometry, L::SurfaceVisibility, L::LightCollection, L::Grouping,
				L::SceneDecode, L::ScenePrepare, L::SceneModel, L::Clusters, L::SurfaceVisibility, L::StaticGuide, L::Acceleration, L::AlphaBake, L::CharacterPrepare };
			constexpr std::array load{ L::SceneDecode, L::SceneModel, L::ScenePrepare, L::Acceleration,
				L::SceneDecode, L::ScenePrepare, L::Grouping, L::Clusters, L::RuntimeGeometry, L::LightCollection,
				L::SceneDecode, L::ScenePrepare, L::Acceleration, L::LightCollection, L::StaticGuide, L::SurfaceVisibility, L::AlphaBake, L::CharacterPrepare };
			// Under engine/FXC pressure do not promote background residency over imminent render work, even during a load. Both schedules include every lane.
			const auto& order = loading && engineCpuFraction < 0.9 && !shaderCompiling ? load : gameplay;
			for (size_t n = 0; n < order.size(); ++n) {
				const auto lane = order[cursor++ % order.size()];
				if (RunnableLocked(lane))
					return lane;
			}
			return L::Count;
		}

		void Run()
		{
			for (;;) {
				Entry entry;
				TaskLane lane;
				bool isLoading;
				unsigned concurrent;
				{
					std::scoped_lock lock(mutex);
					lane = SelectLocked();
					if (lane == TaskLane::Count) {
						--runners;
						return;
					}
					const auto i = static_cast<size_t>(lane);
					entry = std::move(pending[i].front());
					pending[i].pop_front();
					++counters[i].active;
					if (IsBackgroundTask(lane)) {
						++backgroundActive;
						if (adaptiveEnabled && accepting)
							admittedUs += std::max(100.0, predictedUs[i]);
					}
					concurrent = ++active;
					peakActive = std::max(peakActive, concurrent);
					isLoading = loading && engineCpuFraction < 0.9 && !shaderCompiling;
				}
				const auto started = tick();
				bool failed = false;
				if (onWorker) {
					try { onWorker(lane, isLoading); } catch (...) {}
				}
				try {
					entry.task();
				} catch (...) {
					failed = true;
					if (onError) {
						try { onError(lane); } catch (...) {}
					}
				}
				const auto ended = tick();
				// Drop producer captures before exposing the next runnable task.
				entry.task = {};
				const double queueUs = Elapsed(entry.queued, started);
				const double executionUs = Elapsed(started, ended);
				{
					std::scoped_lock lock(mutex);
					auto& stats = counters[static_cast<size_t>(lane)];
					--stats.active;
					if (IsBackgroundTask(lane))
						--backgroundActive;
					--active;
					++stats.completed;
					stats.failed += failed;
					stats.lastQueueUs = queueUs;
					stats.lastExecutionUs = executionUs;
					stats.totalExecutionUs += executionUs;
					auto& prediction = predictedUs[static_cast<size_t>(lane)];
					prediction = prediction > 0 ? prediction * 0.8 + executionUs * 0.2 : executionUs;
				}
				if (onSample) {
					try { onSample(lane, queueUs, executionUs, concurrent); } catch (...) {}
				}
			}
		}

		const unsigned capacity;
		const Clock tick;
		const int64_t ticksPerSecond;
		const WorkerHook onWorker;
		const ErrorHook onError;
		const SampleHook onSample;
		mutable std::mutex mutex;
		std::mutex closeMutex;
		std::array<std::deque<Entry>, kTaskLaneCount> pending;
		std::array<TaskLaneStats, kTaskLaneCount> counters{};
		size_t cursor = 0;
		unsigned runners = 0, active = 0, peakActive = 0, backgroundActive = 0;
		bool accepting = true, loading = false, shaderCompiling = false, overdrive = false;
		double engineCpuFraction = 0, captureEmaUs = 0;
		bool adaptiveEnabled = false, budgetWindowStarted = false;
		uint32_t budgetFrame = 0;
		int64_t budgetTick = 0;
		double captureTotalUs = 0, lastCaptureTotalUs = 0, lastWorkerTotalUs = 0;
		double adaptiveScale = 1.0, adaptiveCaptureUs = 0, adaptiveWorkUs = 0, admittedUs = 0;
		std::array<double, kTaskLaneCount> predictedUs{};
		EngineRequestQueue<> engineRequests;
		std::unique_ptr<BS::thread_pool<>> pool;
	};

	// Lazy creation only when DX12 is actually active. Shutdown is terminal for the boot session and is independent of shader cache lifetime.
	std::shared_ptr<TaskScheduler> GetTaskScheduler();
	std::shared_ptr<TaskScheduler> PeekTaskScheduler();
	void UpdateTaskWorkload(TaskScheduler& scheduler, bool loading, uint32_t frame);
	void ShutdownTaskScheduler();
}
