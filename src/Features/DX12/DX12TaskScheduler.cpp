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

			~SchedulerService()
			{
				if (scheduler)
					scheduler->Close();
			}
		};

		SchedulerService& Service()
		{
			static SchedulerService service;
			return service;
		}

		void ConfigureWorker(TaskLane lane, bool loading)
		{
			thread_local int previousPriority = THREAD_PRIORITY_ERROR_RETURN;
			thread_local bool named = false;
			const bool scene = lane == TaskLane::SceneDecode || lane == TaskLane::SceneModel || lane == TaskLane::ScenePrepare;
			const bool critical = lane == TaskLane::SurfaceVisibility || lane == TaskLane::LightCollection || lane == TaskLane::Grouping || lane == TaskLane::CharacterPrepare;
			const int priority = loading && scene ? THREAD_PRIORITY_ABOVE_NORMAL :
			                     critical         ? THREAD_PRIORITY_NORMAL :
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

		void ReportSample(TaskLane lane, [[maybe_unused]] double queueUs, [[maybe_unused]] double executionUs, [[maybe_unused]] unsigned concurrent)
		{
			constexpr std::array queueNames{ "DX12.Acceleration.QueueUs", "DX12.Clusters.QueueUs",
				"DX12.Grouping.QueueUs", "DX12.RuntimeGeometry.QueueUs", "DX12.SceneDecode.QueueUs",
				"DX12.SceneModel.QueueUs", "DX12.ScenePrepare.QueueUs", "DX12.LightCollection.QueueUs",
				"DX12.StaticGuide.QueueUs", "DX12.SurfaceVisibility.QueueUs", "DX12.AlphaBake.QueueUs", "DX12.CharacterPrepare.QueueUs" };
			constexpr std::array executionNames{ "DX12.Acceleration.ExecutionUs", "DX12.Clusters.ExecutionUs",
				"DX12.Grouping.ExecutionUs", "DX12.RuntimeGeometry.ExecutionUs", "DX12.SceneDecode.ExecutionUs",
				"DX12.SceneModel.ExecutionUs", "DX12.ScenePrepare.ExecutionUs", "DX12.LightCollection.ExecutionUs",
				"DX12.StaticGuide.ExecutionUs", "DX12.SurfaceVisibility.ExecutionUs", "DX12.AlphaBake.ExecutionUs", "DX12.CharacterPrepare.ExecutionUs" };
			[[maybe_unused]] const auto index = static_cast<size_t>(lane);
			TracyPlot(queueNames[index], queueUs);
			TracyPlot(executionNames[index], executionUs);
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
				service.scheduler->SetPressure(0.0, false, globals::features::dx12NativeScene.RTShadowsOverdrive());
				logger::info("[DX12] Independent task pool initialized with {} workers", service.scheduler->Capacity());
			} catch (const std::exception& error) {
				logger::error("[DX12] Task pool initialization failed: {}", error.what());
			}
		}
		return service.scheduler;
	}

	std::shared_ptr<TaskScheduler> PeekTaskScheduler()
	{
		auto& service = Service();
		std::scoped_lock lock(service.mutex);
		return service.scheduler;
	}

	void UpdateTaskWorkload(TaskScheduler& scheduler, bool loading)
	{
		scheduler.SetLoading(loading);
		thread_local int64_t previousTick = 0;
		thread_local uint64_t previousCpu = 0;
		const auto now = Util::GetQpcTicks();
		const auto elapsed = Util::QpcElapsedUs(previousTick, now, Util::GetQpcFrequency());
		if (previousTick && elapsed < 100'000.0)
			return;
		FILETIME creation{}, exit{}, kernel{}, user{};
		if (!GetThreadTimes(GetCurrentThread(), &creation, &exit, &kernel, &user))
			return;
		const auto value = [](const FILETIME& time) { return (uint64_t(time.dwHighDateTime) << 32) | time.dwLowDateTime; };
		const auto cpu = value(kernel) + value(user);
		const double pressure = previousTick && elapsed > 0 && cpu >= previousCpu ? std::clamp(double(cpu - previousCpu) / (10.0 * elapsed), 0.0, 1.0) : 0.0;
		previousTick = now;
		previousCpu = cpu;
		const bool compiling = globals::shaderCache && globals::shaderCache->GetDispatchedCompilationCount() != 0;
		const auto unified = WorkloadBudget().ObserveEnginePressure(pressure, compiling, elapsed / 1000.0);
		[[maybe_unused]] const auto backgroundLimit = scheduler.SetPressure(unified.cpuFraction, unified.compiling,
			globals::features::dx12NativeScene.RTShadowsOverdrive(), unified.requestedStage);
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
