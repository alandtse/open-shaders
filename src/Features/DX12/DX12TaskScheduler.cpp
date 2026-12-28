#include "DX12TaskScheduler.h"

#include "DX12Control.h"
#include "DX12NativeScene.h"
#include "Globals.h"
#include "ShaderCache.h"
#include "Utils/PerfUtils.h"
#include "Utils/TracyZones.h"

#include <Windows.h>
#include <exception>

namespace DX12
{
	namespace
	{
		struct SchedulerService
		{
			std::mutex mutex;
			std::shared_ptr<TaskScheduler> scheduler;
			bool closed = false;
		};

		SchedulerService& Service()
		{
			// Windows ends the workers before static destructors run, so closing the pool there would never return.
			static auto& service = *new SchedulerService;
			return service;
		}

		void ConfigureWorker(TaskLane lane, bool loading)
		{
			thread_local int previousPriority = THREAD_PRIORITY_ERROR_RETURN;
			thread_local bool named = false;
			const auto kind = kTaskLanePolicies[static_cast<size_t>(lane)].priority;
			const int priority = loading && kind == WorkerPriority::LoadingScene ? THREAD_PRIORITY_ABOVE_NORMAL :
			                     kind == WorkerPriority::Deadline                ? THREAD_PRIORITY_NORMAL :
			                                                                       THREAD_PRIORITY_BELOW_NORMAL;
			if (previousPriority != priority && SetThreadPriority(GetCurrentThread(), priority))
				previousPriority = priority;
			if (!named) {
				tracy::SetThreadName("DX12 worker");
				named = true;
			}
		}

		void ReportError(TaskLane lane)
		{
			logger::error("[DX12] {} task failed", kTaskLaneNames[static_cast<size_t>(lane)]);
		}

		bool OfferShaderWorker(TaskScheduler::Task task)
		{
			auto* cache = globals::shaderCache;
			if (!cache || globals::game::quitGame || cache->GetDispatchedCompilationCount())
				return false;
			auto& pool = cache->compilationPool;
			constexpr size_t kCompilerReserve = 1;
			if (pool.get_tasks_total() + kCompilerReserve >= pool.get_thread_count())
				return false;
			pool.detach_task(std::move(task));
			return true;
		}

		void ReportSample(TaskLane lane, [[maybe_unused]] double queueUs, [[maybe_unused]] double executionUs, [[maybe_unused]] unsigned concurrent)
		{
			[[maybe_unused]] const auto& policy = kTaskLanePolicies[static_cast<size_t>(lane)];
			TracyPlot(policy.queuePlot, queueUs);
			TracyPlot(policy.executionPlot, executionUs);
			TracyPlot("DX12.ConcurrentTasks", int64_t(concurrent));
		}
	}

	std::shared_ptr<TaskScheduler> GetTaskScheduler()
	{
		if (!globals::features::dx12Control.IsActive() || globals::game::isVR || globals::game::quitGame)
			return {};
		auto& service = Service();
		std::scoped_lock lock(service.mutex);
		if (service.closed)
			return {};
		if (!service.scheduler) {
			try {
				const auto logical = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
				service.scheduler = std::make_shared<TaskScheduler>(TaskWorkerCount(logical),
					Util::GetQpcTicks, Util::GetQpcFrequency(), ConfigureWorker, ReportError, ReportSample);
				if (globals::features::dx12Control.ExecutesRaytracedIllumination())
					service.scheduler->EnableWorkerSharing(IlluminationHelperLimit(logical), OfferShaderWorker);
				service.scheduler->SetPressure(0.0, false, globals::features::dx12NativeScene().RTShadowsOverdrive());
				logger::info("[DX12] Independent task pool initialized with {} workers", service.scheduler->Capacity());
			} catch (const std::exception& error) {
				logger::error("[DX12] Task pool initialization failed: {}", error.what());
			}
		}
		return service.scheduler;
	}

	std::shared_ptr<TaskScheduler> PeekTaskScheduler()
	{
		if (!globals::features::dx12Control.UsesNativeLLF())
			return {};
		auto& service = Service();
		std::scoped_lock lock(service.mutex);
		return service.scheduler;
	}

	void UpdateTaskWorkload(TaskScheduler& scheduler, bool loading)
	{
		constexpr double kPressureSampleIntervalUs = 100'000.0;
		constexpr double kFileTimeTicksPerUs = 10.0;
		scheduler.SetLoading(loading);
		thread_local int64_t previousTick = 0;
		thread_local uint64_t previousCpu = 0;
		const auto now = Util::GetQpcTicks();
		const auto elapsed = Util::QpcElapsedUs(previousTick, now, Util::GetQpcFrequency());
		if (previousTick && elapsed < kPressureSampleIntervalUs)
			return;
		FILETIME creation{}, exit{}, kernel{}, user{};
		if (!GetThreadTimes(GetCurrentThread(), &creation, &exit, &kernel, &user))
			return;
		const auto value = [](const FILETIME& time) { return (uint64_t(time.dwHighDateTime) << 32) | time.dwLowDateTime; };
		const auto cpu = value(kernel) + value(user);
		const double pressure = previousTick && elapsed > 0 && cpu >= previousCpu ? std::clamp(double(cpu - previousCpu) / (kFileTimeTicksPerUs * elapsed), 0.0, 1.0) : 0.0;
		previousTick = now;
		previousCpu = cpu;
		const bool compiling = globals::shaderCache && globals::shaderCache->GetDispatchedCompilationCount() != 0;
		const auto unified = WorkloadBudget().ObserveEnginePressure(pressure, compiling, elapsed / 1000.0);
		[[maybe_unused]] const auto backgroundLimit = scheduler.SetPressure(unified.cpuFraction, unified.compiling,
			globals::features::dx12NativeScene().RTShadowsOverdrive(), unified.requestedStage);
		TracyPlot("DX12.BackgroundWorkerLimit", int64_t(backgroundLimit));
		TracyPlot("DX12.EngineThreadCPUFraction", pressure);
		TracyPlot("DX12.EngineThreadCPUFractionSmoothed", unified.cpuFraction);
		[[maybe_unused]] const auto admission = WorkloadBudget().Snapshot().engineWork;
		TracyPlot("DX12.EngineWork.LiveLightSkipped", int64_t(admission[0].skipped));
		TracyPlot("DX12.EngineWork.PreparedLightSkipped", int64_t(admission[1].skipped));
		TracyPlot("DX12.EngineWork.RigidRefreshSkipped", int64_t(admission[2].skipped));
		TracyPlot("DX12.EngineWork.RenderObservationSkipped", int64_t(admission[3].skipped));
		TracyPlot("DX12.EngineWork.PredictiveCaptureSkipped", int64_t(admission[4].skipped));
	}

	void ShutdownTaskScheduler()
	{
		if (!globals::features::dx12Control.UsesNativeLLF())
			return;
		std::shared_ptr<TaskScheduler> scheduler;
		{
			auto& service = Service();
			std::scoped_lock lock(service.mutex);
			service.closed = true;
			scheduler = std::move(service.scheduler);
		}
		if (scheduler)
			scheduler->Close();
	}
}
