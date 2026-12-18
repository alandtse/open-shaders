#pragma once

#include "AdaptiveWorkloadBudget.h"
#include "DX12EngineRequests.h"
#include "SceneCapturePolicy.h"

#include <BS_thread_pool.hpp>
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <utility>

namespace DX12
{
	/** @brief Returns the worker count for the independent DX12 task pool. */
	constexpr unsigned TaskWorkerCount(unsigned logicalProcessors)
	{
		return std::max(1u, unsigned((uint64_t(logicalProcessors) + 1u) / 2u));
	}

	/** @brief Task queues with independent limits and urgency. */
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

	/** @brief Number of task lanes. */
	inline constexpr size_t kTaskLaneCount = static_cast<size_t>(TaskLane::Count);
	/** @brief Scheduling urgency classes for worker admission. */
	enum class WorkerPriority : uint8_t
	{
		Background,
		Deadline,
		LoadingScene
	};

	/** @brief Static scheduling policy for one task lane. */
	struct TaskLanePolicy
	{
		const char* name;
		const char* queuePlot;
		const char* executionPlot;
		double deadlineUs;
		WorkerPriority priority;
		bool background;
		bool serial;
	};

#define DX12_TASK_POLICY(name, deadline, priority, background, serial) \
	{ #name, "DX12." #name ".QueueUs", "DX12." #name ".ExecutionUs", deadline, WorkerPriority::priority, background, serial }
	/** @brief Per-lane scheduling policies. */
	inline constexpr std::array<TaskLanePolicy, kTaskLaneCount> kTaskLanePolicies{ { DX12_TASK_POLICY(Acceleration, 4000, Background, false, false),
		DX12_TASK_POLICY(Clusters, 8000, Background, false, false),
		DX12_TASK_POLICY(Grouping, 2500, Deadline, false, false),
		DX12_TASK_POLICY(RuntimeGeometry, 6000, Background, true, false),
		DX12_TASK_POLICY(SceneDecode, 24000, LoadingScene, true, false),
		DX12_TASK_POLICY(SceneModel, 24000, LoadingScene, true, true),
		DX12_TASK_POLICY(ScenePrepare, 24000, LoadingScene, true, false),
		DX12_TASK_POLICY(LightCollection, 1500, Deadline, false, false),
		DX12_TASK_POLICY(StaticGuide, 10000, Background, true, false),
		DX12_TASK_POLICY(SurfaceVisibility, 500, Deadline, false, false),
		DX12_TASK_POLICY(AlphaBake, 48000, Background, true, true),
		DX12_TASK_POLICY(CharacterPrepare, 1000, Deadline, false, true) } };
#undef DX12_TASK_POLICY

	/** @brief Display names for the task lanes. */
	inline constexpr auto kTaskLaneNames = [] {
		std::array<const char*, kTaskLaneCount> names{};
		for (size_t i = 0; i < names.size(); ++i)
			names[i] = kTaskLanePolicies[i].name;
		return names;
	}();

	/** @brief Returns the concurrency limit for one lane, serializing serial lanes. */
	constexpr unsigned TaskLaneLimit(TaskLane lane, unsigned capacity)
	{
		return lane < TaskLane::Count && kTaskLanePolicies[static_cast<size_t>(lane)].serial ? 1u : capacity;
	}

	/** @brief Reports whether a lane runs background work. */
	constexpr bool IsBackgroundTask(TaskLane lane)
	{
		return lane < TaskLane::Count && kTaskLanePolicies[static_cast<size_t>(lane)].background;
	}

	/** @brief Computes the background concurrency limit from capacity and pressure. */
	constexpr unsigned BackgroundTaskLimit(unsigned capacity, bool loading, double engineCpu, bool compiling, bool overdrive, unsigned requestedStage = 0)
	{
		capacity = std::max(1u, capacity);
		const unsigned reserve = loading ? 0u : (overdrive || capacity > 4u ? 1u : std::max(1u, capacity / 2u));
		unsigned limit = capacity > reserve ? capacity - reserve : 1u;
		if (compiling)
			return std::min(limit, std::max(1u, capacity / 4u));
		if (engineCpu >= 0.9)
			limit = std::min(limit, std::max(1u, capacity / 2u));
		else if (engineCpu >= 0.75)
			limit = std::min(limit, std::max(1u, capacity * 3u / 4u));
		if (!loading) {
			const unsigned pressure = overdrive ? (requestedStage > 2u ? requestedStage - 2u : 0u) : requestedStage;
			if (pressure >= 6u)
				limit = std::min(limit, std::max(1u, capacity / 4u));
			else if (pressure >= 4u)
				limit = std::min(limit, std::max(1u, capacity / 2u));
			else if (pressure >= 2u)
				limit = std::min(limit, std::max(1u, capacity * 3u / 4u));
		}
		return limit;
	}

	/** @brief Restricts background concurrency growth to one worker per 500 ms of headroom. */
	struct BackgroundConcurrency
	{
		unsigned limit = 1;
		int64_t recoverySince = 0;

		/** @brief Updates the background concurrency limit toward the desired value. */
		void Update(unsigned desired, int64_t now, int64_t frequency, bool loading)
		{
			if (desired <= limit || loading) {
				limit = desired;
				recoverySince = 0;
				return;
			}
			if (!recoverySince || now < recoverySince) {
				recoverySince = now;
				return;
			}
			if (frequency > 0 && double(now - recoverySince) / double(frequency) >= 0.5) {
				++limit;
				recoverySince = now;
			}
		}
	};

	/** @brief Returns the maximum pending queue size for a lane. */
	constexpr size_t TaskLaneQueueLimit(TaskLane lane, unsigned capacity = 1u)
	{
		switch (lane) {
		case TaskLane::CharacterPrepare:
			return 2;
		case TaskLane::SceneDecode:
			return 128;
		case TaskLane::RuntimeGeometry:
			return size_t(std::max(1u, capacity)) * 4u;
		case TaskLane::SceneModel:
		case TaskLane::ScenePrepare:
		case TaskLane::LightCollection:
		case TaskLane::Grouping:
			return 64;
		default:
			return 8;
		}
	}

	/** @brief Cumulative activity counters for one task lane. */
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

	/** @brief Snapshot of scheduler capacity, pressure and lane counters. */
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

	/** @brief Lane-bounded task scheduler whose workers never wait on children or GPU fences. */
	class TaskScheduler
	{
	public:
		/** @brief Callable task executed by the scheduler. */
		using Task = std::function<void()>;
		/** @brief Clock callback returning ticks. */
		using Clock = int64_t (*)();
		/** @brief Callback invoked when a worker starts a task. */
		using WorkerHook = void (*)(TaskLane, bool);
		/** @brief Callback invoked when a task throws. */
		using ErrorHook = void (*)(TaskLane);
		/** @brief Callback invoked with task timing samples. */
		using SampleHook = void (*)(TaskLane, double, double, unsigned);

		/** @brief Creates a scheduler with the given worker count, clock and callbacks. */
		explicit TaskScheduler(unsigned workers, Clock clock,
			int64_t frequency, WorkerHook workerHook = nullptr,
			ErrorHook errorHook = nullptr, SampleHook sampleHook = nullptr) :
			capacity(std::max(1u, workers)), tick(clock), ticksPerSecond(frequency),
			onWorker(workerHook), onError(errorHook), onSample(sampleHook),
			background{ BackgroundTaskLimit(capacity, false, 0.0, false, false) },
			pool(std::make_unique<BS::thread_pool<>>(capacity))
		{}

		/** @brief Closes the scheduler and joins its workers. */
		~TaskScheduler() { Close(); }
		/** @brief Disables copying a scheduler. */
		TaskScheduler(const TaskScheduler&) = delete;
		/** @brief Disables assigning a scheduler. */
		TaskScheduler& operator=(const TaskScheduler&) = delete;

		/** @brief Returns the configured worker capacity. */
		unsigned Capacity() const { return capacity; }
		/** @brief Returns the queue of engine-phase requests. */
		EngineRequestQueue<>& EngineRequests() { return engineRequests; }

		/** @brief Admits owner-thread engine work through the shared workload budget. */
		static bool AdmitEngineWork(EngineWork kind, uint64_t identity, uint32_t frame, uint32_t lastUpdate,
			double distance, bool excluded = false, bool required = false)
		{
			return WorkloadBudget().AdmitEngineWork(kind, identity, frame, lastUpdate, distance, excluded, required);
		}

		/** @brief Submits a task to a lane when admission permits. */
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
			if (runners < capacity && HasRunnableLocked() && !StartRunnerLocked() && !runners) {
				queue.pop_back();
				++stats.rejected;
				return false;
			}
			++stats.submitted;
			return true;
		}

		/** @brief Switches scheduling between interactive and loading priorities. */
		void SetLoading(bool value)
		{
			std::scoped_lock lock(mutex);
			if (loading == value)
				return;
			loading = value;
			RefreshBackgroundLocked();
			WakeRunnableLocked();
		}

		/** @brief Updates workload pressure and returns the background worker limit. */
		unsigned SetPressure(double engineCpu, bool compiling, bool overdriveMode = false, unsigned stage = 0)
		{
			std::scoped_lock lock(mutex);
			engineCpuFraction = std::isfinite(engineCpu) ? std::clamp(engineCpu, 0.0, 1.0) : engineCpuFraction;
			shaderCompiling = compiling;
			overdrive = overdriveMode;
			requestedStage = std::min(stage, kMaximumWorkloadStage);
			RefreshBackgroundLocked();
			WakeRunnableLocked();
			return BackgroundLimitLocked();
		}

		/** @brief Records one engine capture duration for budget estimation. */
		void RecordEngineCapture(double us)
		{
			if (!(us > 0))
				return;
			std::scoped_lock lock(mutex);
			captureEmaUs = captureEmaUs > 0 ? 0.8 * captureEmaUs + 0.2 * us : us;
		}

		/** @brief Returns the scaled capture time budget for a requested duration. */
		double CaptureBudgetUs(double requestedUs) const
		{
			std::scoped_lock lock(mutex);
			return EngineCaptureBudget(requestedUs, engineCpuFraction, shaderCompiling, loading ? 0u : requestedStage);
		}

		/** @brief Returns how many captures may run given the measured capture cost. */
		unsigned CaptureAllowance(bool isLoading, double sliceUs) const
		{
			std::scoped_lock lock(mutex);
			if (!isLoading)
				return 1;
			const double budget = EngineCaptureBudget(sliceUs, engineCpuFraction, shaderCompiling);
			return captureEmaUs > 0 ? unsigned(std::clamp(budget / captureEmaUs, 1.0, double(capacity))) : capacity;
		}

		/** @brief Records a publication for a lane. */
		void RecordPublication(TaskLane lane)
		{
			std::scoped_lock lock(mutex);
			auto& stats = counters[static_cast<size_t>(lane)];
			++stats.publications;
			stats.lastPublicationTick = tick();
		}

		/** @brief Records a cancellation for a lane. */
		void RecordCancellation(TaskLane lane)
		{
			std::scoped_lock lock(mutex);
			++counters[static_cast<size_t>(lane)].canceled;
		}

		/** @brief Returns a thread-safe snapshot of scheduler state. */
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

		/** @brief Closes the scheduler and drains accepted tasks. */
		void Close()
		{
			std::scoped_lock closing(closeMutex);
			{
				std::scoped_lock lock(mutex);
				accepting = false;
			}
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

		double Elapsed(int64_t start, int64_t end) const
		{
			return start > 0 && end >= start && ticksPerSecond > 0 ?
			           double(end - start) * 1'000'000.0 / double(ticksPerSecond) :
			           0.0;
		}

		unsigned BackgroundLimitLocked() const
		{
			return accepting ? background.limit : capacity;
		}

		void RefreshBackgroundLocked()
		{
			const unsigned desired = BackgroundTaskLimit(capacity, loading, engineCpuFraction, shaderCompiling, overdrive, requestedStage);
			background.Update(desired, tick(), ticksPerSecond, loading);
		}

		bool StartRunnerLocked()
		{
			++runners;
			try {
				pool->detach_task([this] { Run(); });
				return true;
			} catch (...) {
				--runners;
				return false;
			}
		}

		void WakeRunnableLocked()
		{
			if (accepting && pool && runners < capacity && HasRunnableLocked())
				StartRunnerLocked();
		}

		bool RunnableLocked(TaskLane lane) const
		{
			const auto i = static_cast<size_t>(lane);
			return !pending[i].empty() && counters[i].active < TaskLaneLimit(lane, capacity) &&
			       (!IsBackgroundTask(lane) || (backgroundActive < BackgroundLimitLocked() &&
												   (!accepting || loading || capacity == 1u || active < capacity - 1u)));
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
				const auto now = tick();
				L best = L::Count;
				double bestSlack = 0.0;
				for (size_t i = 0; i < kTaskLaneCount; ++i) {
					const auto lane = static_cast<L>(i);
					if (!RunnableLocked(lane))
						continue;
					const double slack = kTaskLanePolicies[i].deadlineUs - Elapsed(pending[i].front().queued, now);
					if (best == L::Count || slack < bestSlack) {
						best = lane;
						bestSlack = slack;
					}
				}
				return best;
			}
			// Weighted round robin during loading; every eligible lane receives service.
			constexpr std::array order{ L::SceneDecode, L::SceneModel, L::ScenePrepare, L::Acceleration,
				L::SceneDecode, L::ScenePrepare, L::Grouping, L::Clusters, L::RuntimeGeometry, L::LightCollection,
				L::SceneDecode, L::ScenePrepare, L::Acceleration, L::LightCollection, L::StaticGuide, L::SurfaceVisibility, L::AlphaBake, L::CharacterPrepare };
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
					if (IsBackgroundTask(lane))
						++backgroundActive;
					concurrent = ++active;
					peakActive = std::max(peakActive, concurrent);
					isLoading = loading && engineCpuFraction < 0.9 && !shaderCompiling;
				}
				const auto started = tick();
				bool failed = false;
				if (onWorker) {
					try {
						onWorker(lane, isLoading);
					} catch (...) {}
				}
				try {
					entry.task();
				} catch (...) {
					failed = true;
					if (onError) {
						try {
							onError(lane);
						} catch (...) {}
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
				}
				if (onSample) {
					try {
						onSample(lane, queueUs, executionUs, concurrent);
					} catch (...) {}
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
		unsigned requestedStage = 0;
		BackgroundConcurrency background;
		double engineCpuFraction = 0, captureEmaUs = 0;
		EngineRequestQueue<> engineRequests;
		std::unique_ptr<BS::thread_pool<>> pool;
	};

	/** @brief Returns the lazily created task scheduler when DX12 is active. */
	std::shared_ptr<TaskScheduler> GetTaskScheduler();
	/** @brief Returns the task scheduler if it exists without creating one. */
	std::shared_ptr<TaskScheduler> PeekTaskScheduler();
	/** @brief Samples engine pressure and updates the scheduler workload state. */
	void UpdateTaskWorkload(TaskScheduler& scheduler, bool loading);
	/** @brief Terminates the task scheduler for the boot session. */
	void ShutdownTaskScheduler();
}
