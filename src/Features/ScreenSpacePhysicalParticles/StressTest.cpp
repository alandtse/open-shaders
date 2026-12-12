#include "StressTest.h"

#include "Features/ScreenSpacePhysicalParticles/Core/ParticleRuntime.h"
#include "Features/ScreenSpacePhysicalParticles/OrthographicHeightField.h"
#include "Features/ScreenSpacePhysicalParticles/Utils/ComponentTimers.h"
#include "Globals.h"
#include "Profiler.h"
#include "Utils/Game.h"
#include "Utils/PerfUtils.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <format>
#include <limits>
#include <memory>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include <spdlog/sinks/basic_file_sink.h>

#ifdef DEVBENCH_BRIDGE_ENABLED
#	include <DevBenchAPI.h>
#endif

namespace
{
	constexpr float kStressTestDurationSeconds = 60.0F;
	constexpr float kDebugParticlesPerBurstCall = 96.0F;

	using DiagnosticsSnapshot =
		ScreenSpacePhysicalParticles::Core::DiagnosticsSnapshot;

	struct StressTimingSeries
	{
		std::vector<float> gpu;
		std::vector<float> cpu;
	};

	struct StressTestState
	{
		bool running{};
		bool activeThisFrame{};
		bool finishAfterFrame{};
		bool injectParticles{ true };
		float durationSeconds{ kStressTestDurationSeconds };
		float elapsedSeconds{};
		float emissionCredit{};
		std::uint64_t runtimeFrames{};
		std::uint64_t profilerSamples{};
		std::uint64_t incompleteProfilerFrames{};
		std::uint32_t maximumDroppedPasses{};
		std::uint64_t diagnosticsSamples{};
		std::uint64_t lastProfilerSerial{};
		std::uint32_t lastSlotRefusals{};
		std::uint64_t lastDiagnosticsFrame{ std::numeric_limits<std::uint64_t>::max() };
		std::uint64_t burstCallsQueued{};
		std::uint64_t burstCallsRejected{};
		std::uint64_t framesWithoutPlayer{};
		std::uint64_t startFullHeightCaptures{}, startScrollHeightCaptures{};
		std::vector<float> frameTimesMs;
		std::vector<float> totalTrackedGpuMs;
		std::vector<float> simulationGpuMs, renderingGpuMs;
		std::vector<float> collectionCpuMs;
		std::vector<float> totalCoreGpuMs;
		std::vector<float> totalRuntimeGpuMs;
		std::vector<float> totalDebugGpuMs;
		std::vector<std::string> componentPrefixes;
		std::unordered_map<std::string, std::vector<float>> componentGpuMs;
		std::unordered_map<std::string, StressTimingSeries> timings;

		DiagnosticsSnapshot startDiagnostics{};
		DiagnosticsSnapshot latestDiagnostics{};
		bool hasStartDiagnostics{};
		bool hasLatestDiagnostics{};
		std::uint32_t peakAllocated{};
		std::uint32_t peakDynamic{};
		std::uint32_t peakPersistent{};
		std::uint32_t peakVisible{};
		std::uint32_t peakEmitters{};
		std::uint32_t peakClassifierCulled{};
		std::uint32_t peakRenderCandidates{};
		std::uint32_t peakFrustumCulled{};
		std::uint32_t peakDistanceCulled{};
		std::uint32_t peakDisabledRenderers{};
		std::uint32_t peakInvalidRenderClasses{};
		std::uint32_t peakRenderStaleReferences{};
		std::uint32_t peakRenderBinOverflows{};
		std::uint64_t sumClassifierCulled{};
		std::uint64_t sumRenderCandidates{};
		std::uint64_t sumFrustumCulled{};
		std::uint64_t sumDistanceCulled{};
		std::uint64_t sumDisabledRenderers{};
		std::uint64_t sumInvalidRenderClasses{};
		std::uint64_t sumRenderStaleReferences{};
		std::uint64_t sumRenderBinOverflows{};
		std::array<std::uint32_t, ScreenSpacePhysicalParticles::Core::ParticleRuntime::kSimulationClassCount>
			peakBySimulationClass{};
		std::array<std::uint32_t, ScreenSpacePhysicalParticles::Core::ParticleRuntime::kPersistentListCount>
			peakByPersistentList{};
		std::array<std::uint32_t, ScreenSpacePhysicalParticles::Core::ParticleRuntime::kRenderClassCount>
			peakVisibleByRenderClass{};

		std::string lastResult{ "No stress test has run in this session." };
	};

	struct StressSeriesSummary
	{
		float current{};
		float mean{};
		float p50{};
		float p95{};
		float p99{};
		float maximum{};
	};

	struct StressLog
	{
		std::shared_ptr<spdlog::logger> dedicated;
		std::string path{ "CommunityShaders.log" };
	};

	StressTestState stressTest;
	std::atomic_bool gameResetStopPending{};
	struct ProfileRequest
	{
		float seconds;
		bool inject;
	};
	std::atomic<std::shared_ptr<const ProfileRequest>> pendingProfile;
	std::atomic<std::shared_ptr<const json>> publishedProfile;
	std::atomic_bool profileBusy{}, profileStopPending{};
	std::atomic<float> profileElapsed{};

	StressLog& GetStressLog()
	{
		static StressLog log = []() {
			StressLog result{};
			try {
				auto path = logger::log_directory();
				if (!path)
					return result;
				*path /= "SSPPStressTest.log";
				auto sink =
					std::make_shared<spdlog::sinks::basic_file_sink_mt>(path->string(), true);
				result.dedicated =
					std::make_shared<spdlog::logger>("SSPP stress diagnostics", std::move(sink));
				result.dedicated->set_level(spdlog::level::info);
				result.dedicated->flush_on(spdlog::level::info);
				result.dedicated->set_pattern("[%Y-%m-%d %H:%M:%S.%e] [%l] [%t] %v");
				result.path = path->string();
			} catch (const std::exception& e) {
				logger::error("[SSPP Stress] Failed to create SSPPStressTest.log: {}", e.what());
			}
			return result;
		}();
		return log;
	}

	void StressLogLine(std::string_view a_line)
	{
		logger::info("[SSPP Stress] {}", a_line);
		if (const auto& dedicated = GetStressLog().dedicated)
			dedicated->info("[SSPP Stress] {}", a_line);
	}

	bool IsTrackedStressTimer(std::string_view a_name, std::span<const std::string> a_prefixes)
	{
		return std::ranges::any_of(a_prefixes, [&](const std::string& a_prefix) { return a_name.starts_with(a_prefix); });
	}

	std::string ComponentSeriesName(std::string_view a_prefix)
	{
		std::string name;
		for (const char character : a_prefix.substr(0, a_prefix.find("::"))) {
			if (std::isupper(static_cast<unsigned char>(character)) && !name.empty())
				name.push_back('_');
			name.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(character))));
		}
		return name + "_gpu";
	}

	bool IsStressDebugTimer(std::string_view a_name)
	{
		if (a_name.starts_with("SSPP::"))
			a_name.remove_prefix(6);
		return a_name == "DebugParticlePrepare" ||
		       a_name == "DebugParticleRender" ||
		       a_name == "OrthographicHeightDebug" ||
		       a_name == "OrthographicWaterHeightDebug" ||
		       a_name == "RadialDepthDebug" || a_name == "FieldDebug";
	}

	StressSeriesSummary SummarizeSeries(const std::vector<float>& a_samples)
	{
		StressSeriesSummary summary{};
		if (a_samples.empty())
			return summary;

		summary.current = a_samples.back();
		summary.mean = Util::Mean(a_samples);
		summary.maximum = *std::max_element(a_samples.begin(), a_samples.end());
		auto sorted = a_samples;
		std::sort(sorted.begin(), sorted.end());
		summary.p50 = Util::Percentile<float>(sorted, 0.50F);
		summary.p95 = Util::Percentile<float>(sorted, 0.95F);
		summary.p99 = Util::Percentile<float>(sorted, 0.99F);
		return summary;
	}

	std::uint64_t CounterDelta(std::uint64_t a_end, std::uint64_t a_start)
	{
		return a_end >= a_start ? a_end - a_start : a_end;
	}

	void ObserveStressDiagnostics(
		const ScreenSpacePhysicalParticles::Core::ParticleRuntime& a_runtime)
	{
		const auto& diagnostics = a_runtime.Diagnostics();
		if (!stressTest.running || !stressTest.activeThisFrame || !diagnostics.valid ||
			diagnostics.sampledFrame == stressTest.lastDiagnosticsFrame) {
			return;
		}

		stressTest.lastDiagnosticsFrame = diagnostics.sampledFrame;
		stressTest.latestDiagnostics = diagnostics;
		stressTest.hasLatestDiagnostics = true;
		++stressTest.diagnosticsSamples;
		stressTest.peakAllocated = std::max(stressTest.peakAllocated, diagnostics.allocatedCount);
		stressTest.peakDynamic = std::max(stressTest.peakDynamic, diagnostics.dynamicCount);
		stressTest.peakPersistent = std::max(stressTest.peakPersistent, diagnostics.persistentCount);
		stressTest.peakVisible = std::max(stressTest.peakVisible, diagnostics.visibleCount);
		stressTest.peakEmitters = std::max(stressTest.peakEmitters, diagnostics.activeEmitters);
		stressTest.peakClassifierCulled =
			std::max(stressTest.peakClassifierCulled, diagnostics.culledCount);
		stressTest.peakRenderCandidates =
			std::max(stressTest.peakRenderCandidates, diagnostics.renderCandidates);
		stressTest.peakFrustumCulled =
			std::max(stressTest.peakFrustumCulled, diagnostics.frustumCulled);
		stressTest.peakDistanceCulled =
			std::max(stressTest.peakDistanceCulled, diagnostics.distanceCulled);
		stressTest.peakDisabledRenderers =
			std::max(stressTest.peakDisabledRenderers, diagnostics.disabledOrMissingRenderers);
		stressTest.peakInvalidRenderClasses =
			std::max(stressTest.peakInvalidRenderClasses, diagnostics.invalidRenderClasses);
		stressTest.peakRenderStaleReferences =
			std::max(stressTest.peakRenderStaleReferences, diagnostics.renderStaleReferences);
		stressTest.peakRenderBinOverflows =
			std::max(stressTest.peakRenderBinOverflows, diagnostics.renderBinOverflows);
		stressTest.sumClassifierCulled += diagnostics.culledCount;
		stressTest.sumRenderCandidates += diagnostics.renderCandidates;
		stressTest.sumFrustumCulled += diagnostics.frustumCulled;
		stressTest.sumDistanceCulled += diagnostics.distanceCulled;
		stressTest.sumDisabledRenderers += diagnostics.disabledOrMissingRenderers;
		stressTest.sumInvalidRenderClasses += diagnostics.invalidRenderClasses;
		stressTest.sumRenderStaleReferences += diagnostics.renderStaleReferences;
		stressTest.sumRenderBinOverflows += diagnostics.renderBinOverflows;
		for (std::size_t index = 0; index < stressTest.peakBySimulationClass.size(); ++index) {
			stressTest.peakBySimulationClass[index] = std::max(
				stressTest.peakBySimulationClass[index], diagnostics.activeBySimulationClass[index]);
		}
		for (std::size_t index = 0; index < stressTest.peakByPersistentList.size(); ++index) {
			stressTest.peakByPersistentList[index] = std::max(
				stressTest.peakByPersistentList[index], diagnostics.activeByPersistentList[index]);
		}
		for (std::size_t index = 0; index < stressTest.peakVisibleByRenderClass.size(); ++index) {
			stressTest.peakVisibleByRenderClass[index] = std::max(
				stressTest.peakVisibleByRenderClass[index], diagnostics.visibleByRenderClass[index]);
		}
	}

	void ObserveStressTimings()
	{
		if (!stressTest.running || !stressTest.activeThisFrame || !globals::profiler)
			return;
		const auto serial = globals::profiler->GetCapturedFrameCount();
		if (serial == stressTest.lastProfilerSerial)
			return;
		stressTest.lastProfilerSerial = serial;
		++stressTest.profilerSamples;
		const auto refusals = globals::profiler->GetSlotRefusals();
		const auto dropped = refusals - std::exchange(stressTest.lastSlotRefusals, refusals);
		stressTest.incompleteProfilerFrames += dropped != 0;
		stressTest.maximumDroppedPasses = std::max(stressTest.maximumDroppedPasses, dropped);

		for (auto& [_, series] : stressTest.timings) {
			series.gpu.push_back(0.0F);
			series.cpu.push_back(0.0F);
		}

		float totalTracked{};
		float rendering{};
		float totalCore{};
		float totalRuntime{};
		float totalDebug{};
		std::unordered_map<std::string_view, float> componentTotals;
		const auto components = stressTest.componentPrefixes | std::views::drop(1);
		for (const auto& timing : globals::profiler->GetResults()) {
			if (!timing.valid || !IsTrackedStressTimer(timing.name, stressTest.componentPrefixes))
				continue;
			auto [iterator, inserted] = stressTest.timings.try_emplace(timing.name);
			if (inserted) {
				iterator->second.gpu.resize(stressTest.profilerSamples, 0.0F);
				iterator->second.cpu.resize(stressTest.profilerSamples, 0.0F);
			}
			const float gpuMs = timing.activeGpu ? timing.gpuTimeMs : 0.0F;
			const float cpuMs = timing.activeCpu ? timing.cpuTimeMs : 0.0F;
			iterator->second.gpu.back() = gpuMs;
			iterator->second.cpu.back() = cpuMs;
			totalTracked += gpuMs;
			std::string_view name = timing.name;
			if (name.starts_with("SSPP::Rendering::")) {
				rendering += gpuMs;
				name.remove_prefix(std::string_view("SSPP::Rendering::").size());
			}
			const auto component = std::ranges::find_if(
				components, [&](const std::string& a_prefix) { return name.starts_with(a_prefix); });
			if (component != components.end())
				componentTotals[*component] += gpuMs;
			else {
				totalCore += gpuMs;
				if (IsStressDebugTimer(name))
					totalDebug += gpuMs;
				else
					totalRuntime += gpuMs;
			}
		}
		stressTest.totalTrackedGpuMs.push_back(totalTracked);
		stressTest.simulationGpuMs.push_back(std::max(0.0F, totalTracked - rendering));
		stressTest.renderingGpuMs.push_back(rendering);
		stressTest.totalCoreGpuMs.push_back(totalCore);
		stressTest.totalRuntimeGpuMs.push_back(totalRuntime);
		stressTest.totalDebugGpuMs.push_back(totalDebug);
		for (const auto& prefix : components)
			stressTest.componentGpuMs[prefix].push_back(componentTotals[prefix]);
	}

	void BeginStressTest(
		const ScreenSpacePhysicalParticles::Core::ParticleRuntime& a_runtime,
		float a_seconds = kStressTestDurationSeconds, bool a_inject = true)
	{
		const auto previousResult = std::move(stressTest.lastResult);
		stressTest = {};
		stressTest.componentPrefixes = ScreenSpacePhysicalParticles::ComponentTimerPrefixes();
		const auto& heightField = ScreenSpacePhysicalParticles::OrthographicHeightField::GetSingleton();
		stressTest.startFullHeightCaptures = heightField.FullCaptureCount();
		stressTest.startScrollHeightCaptures = heightField.ScrollCaptureCount();
		stressTest.running = true;
		stressTest.durationSeconds = a_seconds;
		stressTest.injectParticles = a_inject;
		profileBusy.store(true, std::memory_order_release);
		profileElapsed.store(0, std::memory_order_relaxed);
		publishedProfile.store(std::make_shared<const json>(json{
								   { "status", "running" }, { "seconds", a_seconds }, { "inject", a_inject } }),
			std::memory_order_release);
		stressTest.lastResult = previousResult;
		stressTest.lastProfilerSerial =
			globals::profiler ? globals::profiler->GetCapturedFrameCount() : 0;
		stressTest.lastSlotRefusals = globals::profiler ? globals::profiler->GetSlotRefusals() : 0;
		const auto& diagnostics = a_runtime.Diagnostics();
		if (diagnostics.valid) {
			stressTest.startDiagnostics = diagnostics;
			stressTest.latestDiagnostics = diagnostics;
			stressTest.hasStartDiagnostics = true;
			stressTest.hasLatestDiagnostics = true;
			stressTest.lastDiagnosticsFrame = diagnostics.sampledFrame;
			stressTest.peakAllocated = diagnostics.allocatedCount;
			stressTest.peakDynamic = diagnostics.dynamicCount;
			stressTest.peakPersistent = diagnostics.persistentCount;
			stressTest.peakVisible = diagnostics.visibleCount;
			stressTest.peakEmitters = diagnostics.activeEmitters;
			std::copy(
				std::begin(diagnostics.activeBySimulationClass),
				std::end(diagnostics.activeBySimulationClass),
				stressTest.peakBySimulationClass.begin());
			std::copy(
				std::begin(diagnostics.activeByPersistentList),
				std::end(diagnostics.activeByPersistentList),
				stressTest.peakByPersistentList.begin());
			std::copy(
				std::begin(diagnostics.visibleByRenderClass),
				std::end(diagnostics.visibleByRenderClass),
				stressTest.peakVisibleByRenderClass.begin());
		}

		StressLogLine(std::format(
			"BEGIN duration_s={:.1f} capacity={} inject={} log=\"{}\"",
			stressTest.durationSeconds,
			a_runtime.Capacity(),
			stressTest.injectParticles,
			GetStressLog().path));
	}

	void LogStressSnapshot(std::string_view a_label, const DiagnosticsSnapshot& a_snapshot)
	{
		StressLogLine(std::format(
			"DIAGNOSTICS {} sampled_frame={} capacity={} free={} allocated={} dynamic={} persistent={} visible={} culled={} emitters={} high_water={}",
			a_label,
			a_snapshot.sampledFrame,
			a_snapshot.capacity,
			a_snapshot.freeCount,
			a_snapshot.allocatedCount,
			a_snapshot.dynamicCount,
			a_snapshot.persistentCount,
			a_snapshot.visibleCount,
			a_snapshot.culledCount,
			a_snapshot.activeEmitters,
			a_snapshot.highWaterMark));
	}

	void WriteStressEndHeader(std::string_view a_reason)
	{
		StressLogLine(std::format(
			"END status={} active_duration_s={:.3f} runtime_frames={} profiler_samples={} diagnostics_samples={} burst_calls_queued={} burst_calls_rejected={} requested_debug_particles={} frames_without_player={}",
			a_reason,
			stressTest.elapsedSeconds,
			stressTest.runtimeFrames,
			stressTest.profilerSamples,
			stressTest.diagnosticsSamples,
			stressTest.burstCallsQueued,
			stressTest.burstCallsRejected,
			static_cast<std::uint64_t>(
				stressTest.burstCallsQueued * static_cast<std::uint64_t>(kDebugParticlesPerBurstCall)),
			stressTest.framesWithoutPlayer));

		if (stressTest.hasStartDiagnostics)
			LogStressSnapshot("start", stressTest.startDiagnostics);
		else
			StressLogLine("DIAGNOSTICS start unavailable");
		if (stressTest.hasLatestDiagnostics)
			LogStressSnapshot("end", stressTest.latestDiagnostics);
		else
			StressLogLine("DIAGNOSTICS end unavailable");
		StressLogLine(std::format(
			"PEAKS allocated={} dynamic={} persistent={} visible={} emitters={}",
			stressTest.peakAllocated,
			stressTest.peakDynamic,
			stressTest.peakPersistent,
			stressTest.peakVisible,
			stressTest.peakEmitters));
	}

	void WriteStressTimingReport()
	{
		const auto logSeries = [](std::string_view a_kind, const std::vector<float>& a_samples) {
			const auto summary = SummarizeSeries(a_samples);
			StressLogLine(std::format(
				"TIMING {} samples={} current_ms={:.4f} mean_ms={:.4f} p50_ms={:.4f} p95_ms={:.4f} p99_ms={:.4f} max_ms={:.4f}",
				a_kind,
				a_samples.size(),
				summary.current,
				summary.mean,
				summary.p50,
				summary.p95,
				summary.p99,
				summary.maximum));
		};
		logSeries("total_tracked_gpu", stressTest.totalTrackedGpuMs);
		logSeries("sspp_core_gpu", stressTest.totalCoreGpuMs);
		logSeries("sspp_runtime_gpu", stressTest.totalRuntimeGpuMs);
		logSeries("sspp_debug_gpu", stressTest.totalDebugGpuMs);
		for (const auto& prefix : stressTest.componentPrefixes | std::views::drop(1))
			logSeries(ComponentSeriesName(prefix), stressTest.componentGpuMs[prefix]);
		const auto frameSummary = SummarizeSeries(stressTest.frameTimesMs);
		StressLogLine(std::format(
			"FRAME_TIME samples={} mean_ms={:.4f} p50_ms={:.4f} p95_ms={:.4f} p99_ms={:.4f} max_ms={:.4f} mean_fps={:.2f} tracked_gpu_percent_of_mean_frame={:.2f}",
			stressTest.frameTimesMs.size(),
			frameSummary.mean,
			frameSummary.p50,
			frameSummary.p95,
			frameSummary.p99,
			frameSummary.maximum,
			Util::CalcFPS(frameSummary.mean),
			frameSummary.mean > 0.0F ?
				100.0F * SummarizeSeries(stressTest.totalTrackedGpuMs).mean / frameSummary.mean :
				0.0F));

		std::vector<std::string> timerNames;
		timerNames.reserve(stressTest.timings.size());
		for (const auto& [name, _] : stressTest.timings)
			timerNames.push_back(name);
		std::sort(timerNames.begin(), timerNames.end());
		for (const auto& name : timerNames) {
			const auto& series = stressTest.timings.at(name);
			const auto gpu = SummarizeSeries(series.gpu);
			const auto cpu = SummarizeSeries(series.cpu);
			StressLogLine(std::format(
				"PASS name=\"{}\" samples={} gpu_current_ms={:.4f} gpu_mean_ms={:.4f} gpu_p50_ms={:.4f} gpu_p95_ms={:.4f} gpu_p99_ms={:.4f} gpu_max_ms={:.4f} cpu_mean_ms={:.4f} cpu_p95_ms={:.4f} cpu_max_ms={:.4f}",
				name,
				series.gpu.size(),
				gpu.current,
				gpu.mean,
				gpu.p50,
				gpu.p95,
				gpu.p99,
				gpu.maximum,
				cpu.mean,
				cpu.p95,
				cpu.maximum));
		}
	}

	void WriteStressCounterReport(
		const DiagnosticsSnapshot& a_start,
		const DiagnosticsSnapshot& a_end)
	{
		const auto logCounter = [&](std::string_view a_name, std::uint64_t a_startValue, std::uint64_t a_endValue) {
			StressLogLine(std::format(
				"COUNTER name={} start={} end={} delta={}",
				a_name,
				a_startValue,
				a_endValue,
				CounterDelta(a_endValue, a_startValue)));
		};
		logCounter("burst_requests", a_start.burstRequests, a_end.burstRequests);
		logCounter("requested_particles", a_start.requestedParticles, a_end.requestedParticles);
		logCounter("granted_particles", a_start.grantedParticles, a_end.grantedParticles);
		logCounter("dropped_particles", a_start.droppedParticles, a_end.droppedParticles);
		logCounter("recycled_particles", a_start.recycledParticles, a_end.recycledParticles);
		logCounter("persistent_requests", a_start.persistentRequests, a_end.persistentRequests);
		logCounter(
			"persistent_particles_requested",
			a_start.persistentParticlesRequested,
			a_end.persistentParticlesRequested);
		logCounter(
			"persistent_particles_granted",
			a_start.persistentParticlesGranted,
			a_end.persistentParticlesGranted);
		logCounter(
			"persistent_particles_dropped",
			a_start.persistentParticlesDropped,
			a_end.persistentParticlesDropped);
		logCounter("free_returns", a_start.freeReturns, a_end.freeReturns);
		logCounter("maintenance_runs", a_start.maintenanceRuns, a_end.maintenanceRuns);
		logCounter("events_produced", a_start.eventsProduced, a_end.eventsProduced);
		logCounter("events_consumed", a_start.eventsConsumed, a_end.eventsConsumed);
		logCounter("stale_references", a_start.staleReferences, a_end.staleReferences);
		logCounter("duplicate_routes", a_start.duplicateRoutes, a_end.duplicateRoutes);
		logCounter("invalid_destinations", a_start.invalidDestinations, a_end.invalidDestinations);
		logCounter("quarantined_particles", a_start.quarantinedParticles, a_end.quarantinedParticles);
		logCounter("invalid_profiles", a_start.invalidProfiles, a_end.invalidProfiles);
		logCounter("list_overflows", a_start.listOverflows, a_end.listOverflows);
		logCounter("event_overflows", a_start.eventOverflows, a_end.eventOverflows);
		logCounter("invalid_collision_rules", a_start.invalidCollisionRules, a_end.invalidCollisionRules);
		logCounter("invalid_emitter_commands", a_start.invalidEmitterCommands, a_end.invalidEmitterCommands);
		logCounter("request_arena_overflows", a_start.requestArenaOverflows, a_end.requestArenaOverflows);
		logCounter("emission_chunk_overflows", a_start.emissionChunkOverflows, a_end.emissionChunkOverflows);
		logCounter(
			"rejected_emitter_commands",
			a_start.rejectedEmitterCommands,
			a_end.rejectedEmitterCommands);
		logCounter(
			"rejected_emitter_handles",
			a_start.rejectedEmitterHandles,
			a_end.rejectedEmitterHandles);
		const auto logFrameCounter = [&](std::string_view a_name,
										 std::uint32_t a_final,
										 std::uint32_t a_peak,
										 std::uint64_t a_sum) {
			StressLogLine(std::format(
				"FRAME_COUNTER name={} final={} sampled_mean={:.2f} peak={} samples={}",
				a_name,
				a_final,
				stressTest.diagnosticsSamples != 0 ?
					static_cast<double>(a_sum) /
						static_cast<double>(stressTest.diagnosticsSamples) :
					0.0,
				a_peak,
				stressTest.diagnosticsSamples));
		};
		logFrameCounter(
			"classifier_culled",
			a_end.culledCount,
			stressTest.peakClassifierCulled,
			stressTest.sumClassifierCulled);
		logFrameCounter(
			"render_candidates",
			a_end.renderCandidates,
			stressTest.peakRenderCandidates,
			stressTest.sumRenderCandidates);
		logFrameCounter(
			"frustum_culled",
			a_end.frustumCulled,
			stressTest.peakFrustumCulled,
			stressTest.sumFrustumCulled);
		logFrameCounter(
			"distance_culled",
			a_end.distanceCulled,
			stressTest.peakDistanceCulled,
			stressTest.sumDistanceCulled);
		logFrameCounter(
			"disabled_or_missing_renderers",
			a_end.disabledOrMissingRenderers,
			stressTest.peakDisabledRenderers,
			stressTest.sumDisabledRenderers);
		logFrameCounter(
			"invalid_render_classes",
			a_end.invalidRenderClasses,
			stressTest.peakInvalidRenderClasses,
			stressTest.sumInvalidRenderClasses);
		logFrameCounter(
			"render_stale_references",
			a_end.renderStaleReferences,
			stressTest.peakRenderStaleReferences,
			stressTest.sumRenderStaleReferences);
		logFrameCounter(
			"render_bin_overflows",
			a_end.renderBinOverflows,
			stressTest.peakRenderBinOverflows,
			stressTest.sumRenderBinOverflows);
	}

	void WriteStressRuntimeBreakdown(
		const ScreenSpacePhysicalParticles::Core::ParticleRuntime& a_runtime,
		const DiagnosticsSnapshot& a_start,
		const DiagnosticsSnapshot& a_end)
	{
		for (std::size_t index = 0; index < std::size(a_end.collisionQueries); ++index) {
			StressLogLine(std::format(
				"COLLISION channel={} queries_delta={} hits_delta={}",
				index,
				CounterDelta(a_end.collisionQueries[index], a_start.collisionQueries[index]),
				CounterDelta(a_end.collisionHits[index], a_start.collisionHits[index])));
		}
		for (std::size_t index = 0; index < std::size(a_end.collisionResponses); ++index) {
			StressLogLine(std::format(
				"COLLISION_RESPONSE response={} delta={}",
				index,
				CounterDelta(a_end.collisionResponses[index], a_start.collisionResponses[index])));
		}
		for (std::size_t index = 0; index < stressTest.peakBySimulationClass.size(); ++index) {
			StressLogLine(std::format(
				"SIMULATION_CLASS id={} final_active={} peak_active={} transitions_delta={}",
				index,
				a_end.activeBySimulationClass[index],
				stressTest.peakBySimulationClass[index],
				CounterDelta(a_end.dynamicTransitions[index], a_start.dynamicTransitions[index])));
		}

		for (const auto& list : a_runtime.PersistentListInfos()) {
			if (list.id >= stressTest.peakByPersistentList.size())
				continue;
			StressLogLine(std::format(
				"PERSISTENT_LIST id={} name=\"{}\" final_active={} peak_active={} capacity={} transitions_delta={} maintenance_interval_s={:.3f}",
				list.id,
				list.name,
				a_end.activeByPersistentList[list.id],
				stressTest.peakByPersistentList[list.id],
				list.capacity,
				CounterDelta(
					a_end.persistentTransitions[list.id], a_start.persistentTransitions[list.id]),
				list.maintenanceIntervalSeconds));
		}
		for (const auto& route : a_runtime.EventRouteInfos()) {
			if (route.id >= std::size(a_end.eventsProducedByRoute))
				continue;
			StressLogLine(std::format(
				"EVENT_ROUTE id={} name=\"{}\" produced_delta={} consumed_delta={}",
				route.id,
				route.name,
				CounterDelta(
					a_end.eventsProducedByRoute[route.id], a_start.eventsProducedByRoute[route.id]),
				CounterDelta(
					a_end.eventsConsumedByRoute[route.id], a_start.eventsConsumedByRoute[route.id])));
		}
		for (const auto& renderer : a_runtime.RendererInfos()) {
			if (renderer.id >= stressTest.peakVisibleByRenderClass.size())
				continue;
			StressLogLine(std::format(
				"RENDERER id={} name=\"{}\" enabled={} ready={} final_visible={} peak_visible={}",
				renderer.id,
				renderer.name,
				renderer.enabled,
				renderer.ready,
				a_end.visibleByRenderClass[renderer.id],
				stressTest.peakVisibleByRenderClass[renderer.id]));
		}
		for (const auto& feature : a_runtime.FeatureInfos()) {
			if (feature.id >= std::size(a_end.liveByFeature))
				continue;
			StressLogLine(std::format(
				"FEATURE id={} key=\"{}\" final_live={} budget={} requested_delta={} granted_delta={} dropped_delta={} budget_clamped_delta={}",
				feature.id,
				feature.stableKey,
				a_end.liveByFeature[feature.id],
				feature.maximumLiveParticles,
				CounterDelta(a_end.requestedByFeature[feature.id], a_start.requestedByFeature[feature.id]),
				CounterDelta(a_end.grantedByFeature[feature.id], a_start.grantedByFeature[feature.id]),
				CounterDelta(a_end.droppedByFeature[feature.id], a_start.droppedByFeature[feature.id]),
				CounterDelta(
					a_end.budgetClampedByFeature[feature.id], a_start.budgetClampedByFeature[feature.id])));
		}
	}

	void WriteStressProfileReport(
		std::string_view a_reason,
		const ScreenSpacePhysicalParticles::Core::ParticleRuntime& a_runtime,
		const DiagnosticsSnapshot& a_end)
	{
		std::string trackedPrefixes;
		for (const auto& prefix : stressTest.componentPrefixes)
			trackedPrefixes += (trackedPrefixes.empty() ? "" : ", ") + prefix;
		StressLogLine(std::format(
			"NOTE total_tracked_gpu includes all {} timers; sspp_debug_gpu isolates the stress-test quad renderer and enabled buffer visualizers.",
			trackedPrefixes));
		stressTest.lastResult = std::format(
			"{} after {:.1f} active seconds; {} profiler samples. Wrote {}",
			a_reason,
			stressTest.elapsedSeconds,
			stressTest.profilerSamples,
			GetStressLog().path);

		const auto summarize = [](const std::vector<float>& samples) {
			const auto summary = SummarizeSeries(samples);
			return json{ { "mean", summary.mean }, { "p50", summary.p50 },
				{ "p95", summary.p95 }, { "p99", summary.p99 }, { "maximum", summary.maximum } };
		};
		json passes = json::array();
		for (const auto& [name, series] : stressTest.timings)
			passes.push_back({ { "name", name }, { "cpuMs", summarize(series.cpu) }, { "gpuMs", summarize(series.gpu) } });
		const auto& heightField = ScreenSpacePhysicalParticles::OrthographicHeightField::GetSingleton();
		const auto fullHeightCaptures = heightField.FullCaptureCount() - stressTest.startFullHeightCaptures;
		const auto scrollHeightCaptures = heightField.ScrollCaptureCount() - stressTest.startScrollHeightCaptures;
		StressLogLine(std::format("HEIGHT_CAPTURES full={} scroll={}", fullHeightCaptures, scrollHeightCaptures));
		publishedProfile.store(std::make_shared<const json>(json{
								   { "status", a_reason }, { "seconds", stressTest.elapsedSeconds },
								   { "inject", stressTest.injectParticles }, { "runtimeFrames", stressTest.runtimeFrames },
								   { "profilerSamples", stressTest.profilerSamples }, { "passes", std::move(passes) },
								   { "profilerCollectionCpuMs", summarize(stressTest.collectionCpuMs) },
								   { "incompleteProfilerFrames", stressTest.incompleteProfilerFrames },
								   { "maximumDroppedPasses", stressTest.maximumDroppedPasses },
								   { "heightField", { { "ready", heightField.Ready() }, { "dimension", heightField.Dimension() },
														{ "center", { heightField.Center().x, heightField.Center().y } }, { "topZ", heightField.TopZ() },
														{ "fullCaptures", fullHeightCaptures }, { "scrollCaptures", scrollHeightCaptures } } },
								   { "trackedGpuMs", summarize(stressTest.totalTrackedGpuMs) },
								   { "simulationGpuMs", summarize(stressTest.simulationGpuMs) },
								   { "renderingGpuMs", summarize(stressTest.renderingGpuMs) },
								   { "activeBySimulationClass", a_end.activeBySimulationClass },
								   { "peakBySimulationClass", stressTest.peakBySimulationClass },
								   { "gameDeltaMs", summarize(stressTest.frameTimesMs) },
								   { "peakAllocated", stressTest.peakAllocated }, { "peakVisible", stressTest.peakVisible },
								   { "burstCalls", stressTest.burstCallsQueued }, { "capacity", a_runtime.Capacity() } }),
			std::memory_order_release);
		profileBusy.store(false, std::memory_order_release);
	}

	void EndStressTest(
		const ScreenSpacePhysicalParticles::Core::ParticleRuntime& a_runtime,
		std::string_view a_reason)
	{
		if (!stressTest.running)
			return;

		ObserveStressDiagnostics(a_runtime);
		ObserveStressTimings();
		stressTest.running = false;
		stressTest.activeThisFrame = false;
		stressTest.finishAfterFrame = false;

		WriteStressEndHeader(a_reason);
		WriteStressTimingReport();
		const DiagnosticsSnapshot empty{};
		const auto& start = stressTest.hasStartDiagnostics ? stressTest.startDiagnostics : empty;
		const auto& end = stressTest.hasLatestDiagnostics ? stressTest.latestDiagnostics : empty;
		WriteStressCounterReport(start, end);
		WriteStressRuntimeBreakdown(a_runtime, start, end);
		WriteStressProfileReport(a_reason, a_runtime, end);
	}

	void UpdateStressTestBeforeFrame(
		ScreenSpacePhysicalParticles::Core::ParticleRuntime& a_runtime,
		float a_deltaTime)
	{
		stressTest.activeThisFrame = false;
		if (!stressTest.running)
			return;

		const bool paused = !globals::game::ui || globals::game::ui->GameIsPaused() ||
		                    a_deltaTime <= 0.0F;
		if (paused || !a_runtime.Ready()) {
			if (globals::profiler) {
				stressTest.lastProfilerSerial = globals::profiler->GetCapturedFrameCount();
				stressTest.lastSlotRefusals = globals::profiler->GetSlotRefusals();
			}
			return;
		}

		auto* player = globals::game::player;
		if (!player) {
			++stressTest.framesWithoutPlayer;
			if (globals::profiler) {
				stressTest.lastProfilerSerial = globals::profiler->GetCapturedFrameCount();
				stressTest.lastSlotRefusals = globals::profiler->GetSlotRefusals();
			}
			return;
		}

		stressTest.activeThisFrame = true;
		stressTest.elapsedSeconds += a_deltaTime;
		++stressTest.runtimeFrames;
		stressTest.frameTimesMs.push_back(a_deltaTime * 1000.0F);
		profileElapsed.store(stressTest.elapsedSeconds, std::memory_order_relaxed);
		stressTest.finishAfterFrame = stressTest.elapsedSeconds >= stressTest.durationSeconds ||
		                              stressTest.runtimeFrames >= 18000;
		if (!stressTest.injectParticles)
			return;

		const auto capacity = static_cast<float>(a_runtime.Capacity());
		float occupancy{};
		if (stressTest.hasLatestDiagnostics && stressTest.latestDiagnostics.capacity != 0) {
			occupancy = static_cast<float>(stressTest.latestDiagnostics.allocatedCount) /
			            static_cast<float>(stressTest.latestDiagnostics.capacity);
		}
		float pressureScale = 1.0F;
		if (occupancy >= 0.95F)
			pressureScale = 0.0F;
		else if (occupancy >= 0.85F)
			pressureScale = 0.35F;
		else if (occupancy < 0.60F)
			pressureScale = 1.25F;

		if (pressureScale == 0.0F) {
			stressTest.emissionCredit = 0.0F;
		} else {
			const float callsPerSecond =
				capacity * 0.75F / (kDebugParticlesPerBurstCall * 3.0F);
			stressTest.emissionCredit = std::min(
				stressTest.emissionCredit + a_deltaTime * callsPerSecond * pressureScale,
				16.0F);
		}
		const auto burstCalls = std::min(
			static_cast<std::uint32_t>(stressTest.emissionCredit), 8U);
		stressTest.emissionCredit -= static_cast<float>(burstCalls);

		const auto eye = Util::GetEyePosition(0);
		const auto yaw = player->GetAngleZ();
		const float3 cameraForward{ std::sin(yaw), std::cos(yaw), 0.0F };
		const float3 cameraRight{ std::cos(yaw), -std::sin(yaw), 0.0F };
		for (std::uint32_t index = 0; index < burstCalls; ++index) {
			const auto phase = static_cast<float>(stressTest.runtimeFrames) * 0.173F +
			                   static_cast<float>(index) * 2.39996F;
			const auto lateral = std::sin(phase);
			const float3 origin{
				eye.x + cameraRight.x * lateral * 48.0F,
				eye.y + cameraRight.y * lateral * 48.0F,
				eye.z + std::cos(phase * 0.73F) * 24.0F
			};
			const float3 direction{
				cameraForward.x + cameraRight.x * lateral * 0.35F,
				cameraForward.y + cameraRight.y * lateral * 0.35F,
				0.08F + 0.24F * std::abs(std::cos(phase))
			};
			if (a_runtime.QueueDebugBurst(origin, direction))
				++stressTest.burstCallsQueued;
			else
				++stressTest.burstCallsRejected;
		}
	}

	void UpdateStressTestAfterFrame(
		const ScreenSpacePhysicalParticles::Core::ParticleRuntime& a_runtime)
	{
		if (!stressTest.running)
			return;
		const auto started = std::chrono::steady_clock::now();
		ObserveStressDiagnostics(a_runtime);
		ObserveStressTimings();
		const auto elapsed = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - started).count();
		stressTest.collectionCpuMs.push_back(elapsed);
		if (stressTest.finishAfterFrame)
			EndStressTest(a_runtime, "completed");
	}

}

namespace ScreenSpacePhysicalParticles::StressTest
{
	void InstallDevBench()
	{
#ifdef DEVBENCH_BRIDGE_ENABLED
		auto* api = DevBenchAPI::GetDevBenchInterface001();
		if (!api)
			return;
		api->RegisterTool("communityshaders.sspp", R"({"description":"Bounded SSPP profiling sampled on the render thread. start observes existing particles; inject=true adds the UI stress workload. Paused gameplay suspends sampling. status returns the last completed per-pass CPU/GPU distributions; missing passes contribute zero. Timings include timestamp overhead. No settings or saves are written.","inputSchema":{"type":"object","properties":{"action":{"type":"string","enum":["start","status","stop"]},"seconds":{"type":"number","minimum":1,"maximum":120},"inject":{"type":"boolean"}}}})", [](void*, const char* args, void* sink, DevBenchAPI::WriteFn write) {
				std::string response;
				try {
					const auto request = json::parse(args ? args : "{}");
					const auto action = request.value("action", std::string("status"));
					json result;
					if (action == "start") {
						const auto seconds = request.value("seconds", 30.0F);
						const auto inject = request.value("inject", false);
						if (!std::isfinite(seconds) || seconds < 1 || seconds > 120)
							throw std::invalid_argument("seconds must be between 1 and 120");
						const auto pending = std::make_shared<const ProfileRequest>(seconds, inject);
						bool expected = false;
						if (!profileBusy.compare_exchange_strong(expected, true))
							throw std::runtime_error("SSPP profile already running");
						pendingProfile.store(pending, std::memory_order_release);
						result = { { "status", "queued" } };
					} else if (action == "stop") {
						profileStopPending.store(true, std::memory_order_release);
						result = { { "status", "stop_queued" } };
					} else if (action == "status") {
						const auto snapshot = publishedProfile.load(std::memory_order_acquire);
						result = snapshot ? *snapshot : json{ { "status", "idle" } };
						result["busy"] = profileBusy.load(std::memory_order_acquire);
						result["elapsedSeconds"] = profileElapsed.load(std::memory_order_relaxed);
					} else {
						throw std::invalid_argument("unknown action");
					}
					response = result.dump();
				} catch (const std::exception& error) {
					response = json{ { "error", error.what() } }.dump();
				} catch (...) {
					response = R"({"error":"SSPP profiling failed"})";
				}
				write(sink, response.c_str()); }, nullptr);
#endif
	}

	void Toggle(Core::ParticleRuntime& a_runtime)
	{
		if (stressTest.running)
			EndStressTest(a_runtime, "manual_stop_partial");
		else {
			bool expected = false;
			if (profileBusy.compare_exchange_strong(expected, true))
				BeginStressTest(a_runtime);
		}
	}

	void RequestStopForGameReset() noexcept
	{
		gameResetStopPending.store(true, std::memory_order_release);
	}

	void UpdateBeforeFrame(Core::ParticleRuntime& a_runtime, float a_deltaTime)
	{
		if (const auto request = pendingProfile.exchange(nullptr, std::memory_order_acq_rel))
			BeginStressTest(a_runtime, request->seconds, request->inject);
		if (profileStopPending.exchange(false, std::memory_order_acq_rel))
			EndStressTest(a_runtime, "manual_stop_partial");
		if (gameResetStopPending.exchange(false, std::memory_order_acq_rel) &&
			stressTest.running) {
			EndStressTest(a_runtime, "game_reset_partial");
		}
		UpdateStressTestBeforeFrame(a_runtime, a_deltaTime);
	}

	void UpdateAfterFrame(const Core::ParticleRuntime& a_runtime)
	{
		UpdateStressTestAfterFrame(a_runtime);
	}

	bool Running() noexcept
	{
		return stressTest.running;
	}

	bool Waiting(const Core::ParticleRuntime& a_runtime) noexcept
	{
		return stressTest.running &&
		       (!a_runtime.Ready() || !globals::game::ui || globals::game::ui->GameIsPaused() ||
				   !globals::game::player);
	}

	float DurationSeconds() noexcept
	{
		return stressTest.durationSeconds;
	}

	float ElapsedSeconds() noexcept
	{
		return stressTest.elapsedSeconds;
	}

	std::uint64_t RuntimeFrames() noexcept
	{
		return stressTest.runtimeFrames;
	}

	std::uint64_t ProfilerSamples() noexcept
	{
		return stressTest.profilerSamples;
	}

	std::string_view LastResult() noexcept
	{
		return stressTest.lastResult;
	}
}
