#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <utility>
#include <vector>

namespace DX12
{
	/** @brief Lowest and highest selectable target frame rate. */
	inline constexpr int kMinTargetFps = 30;
	inline constexpr int kMaxTargetFps = 165;

	/** @brief Fraction of the target frame rate below which the budget counts as overloaded. */
	inline constexpr double kOverloadFpsFraction = 0.95;
	/** @brief Frame time, as a multiple of the target, up to which load may recover; covers displays such as 59.94 Hz. */
	inline constexpr double kRecoveryFrameScale = 1.02;

	/** @brief Frame-time multiple of the target that counts as a severe overload. */
	inline constexpr double kSevereOverloadFrameScale = 1.30;

	/** @brief Toggles and target frame rate for adaptive workload control. */
	struct AdaptiveBudgetSettings
	{
		bool enabled = true;
		int targetFps = 60;
	};

	/** @brief Highest adaptive workload stage index. */
	inline constexpr unsigned kMaximumWorkloadStage = 8;
	/** @brief Distance beyond which lights use staged update intervals. */
	inline constexpr float kDistantLightUnits = 2048.0f;
	/** @brief Distance at which light updates use the longest interval. */
	inline constexpr float kFurthestLightUnits = 4096.0f;
	/** @brief Distance below which mover changes stay deadline-critical. */
	inline constexpr float kSignificantMoverUnits = 16.0f;

	/** @brief Frame interval for character updates at every workload stage. */
	inline constexpr unsigned kCharacterUpdateInterval = 1u;

	/** @brief Largest accepted character pose age in frames; a late update must not remove every character from tracing. */
	inline constexpr uint32_t kMaximumCharacterPoseAge = 4u;

	/** @brief Returns the update interval for a mover at the given stage and distance. */
	inline unsigned MoverUpdateInterval(unsigned stage, float distanceSquared)
	{
		return stage >= 6 && distanceSquared >= kDistantLightUnits * kDistantLightUnits ? 1u << std::min(stage - 5, 3u) : 1u;
	}

	/** @brief Returns the distance from a receiver to a light's effective influence. */
	inline double LightInfluenceDistance(double dx, double dy, double dz, double radius)
	{
		if (!std::isfinite(dx) || !std::isfinite(dy) || !std::isfinite(dz) || !std::isfinite(radius) || radius < 0)
			return 0.0;
		const double distance = std::sqrt(dx * dx + dy * dy + dz * dz);
		return std::isfinite(distance) ? std::max(0.0, distance - radius) : 0.0;
	}

	/** @brief Returns the lights to leave out so that the nearest ones fit, from their distances and indices. */
	inline std::vector<size_t> LightsBeyondCapacity(std::vector<std::pair<double, size_t>> lights, size_t capacity)
	{
		std::vector<size_t> beyond;
		if (lights.size() <= capacity)
			return beyond;
		const auto first = lights.begin() + ptrdiff_t(capacity);
		std::ranges::nth_element(lights, first);
		beyond.reserve(lights.size() - capacity);
		for (auto light = first; light != lights.end(); ++light)
			beyond.push_back(light->second);
		return beyond;
	}

	/** @brief Returns how many eligible lights to exclude at the given governor pressure. */
	inline size_t AppliedLightExclusionCount(double pressure, size_t eligible)
	{
		if (!std::isfinite(pressure) || pressure <= 1.0 || !eligible)
			return 0;
		if (pressure >= 5.0)
			return eligible;
		return std::min(eligible, size_t(std::ceil(double(eligible) * (pressure - 1.0) / 4.0)));
	}

	/** @brief Reports whether an item is due for an update in this frame. */
	inline bool UpdateDue(uint32_t frame, uint64_t identity, unsigned interval, uint32_t lastUpdate)
	{
		if (interval <= 1 || frame - lastUpdate >= interval)
			return true;
		identity ^= identity >> 17;
		identity ^= identity >> 7;
		identity ^= identity >> 4;
		return (uint64_t(frame) + identity) % interval == 0;
	}

	/** @brief Kinds of engine-side work subject to adaptive throttling. */
	enum class EngineWork : size_t
	{
		LiveLight,
		PreparedLight,
		RigidRefresh,
		RenderObservation,
		PredictiveCapture,
		Count
	};
	/** @brief Number of engine work kinds. */
	inline constexpr size_t kEngineWorkCount = static_cast<size_t>(EngineWork::Count);
	/** @brief Display names for the engine work kinds. */
	inline constexpr std::array<const char*, kEngineWorkCount> kEngineWorkNames{
		"Live light", "Prepared light", "Rigid refresh", "Render observation", "Predictive capture"
	};

	/** @brief Returns the update interval for one engine work kind. */
	inline unsigned EngineWorkInterval(EngineWork kind, unsigned stage, double distance, bool excluded)
	{
		if (!stage)
			return 1u;
		switch (kind) {
		case EngineWork::LiveLight:
		case EngineWork::PreparedLight:
			if (!std::isfinite(distance) || distance < kDistantLightUnits)
				return 1u;
			if (excluded && stage >= 2)
				return 1u << std::min(stage - 1, 3u);
			if (distance >= kFurthestLightUnits)
				return 1u << (stage >= 6 ? 3u : stage >= 3 ? 2u :
															 1u);
			return stage >= 7 ? 4u : stage >= 4 ? 2u :
			                                      1u;
		case EngineWork::RigidRefresh:
		case EngineWork::RenderObservation:
			return stage >= 6 && std::isfinite(distance) && distance >= kDistantLightUnits ? 1u << std::min(stage - 5, 3u) : 1u;
		case EngineWork::PredictiveCapture:
			return stage >= 2 ? 1u << std::min(stage - 1, 3u) : 1u;
		default:
			return 1u;
		}
	}

	/** @brief Admitted and skipped counters for one engine work kind. */
	struct EngineWorkCounter
	{
		uint64_t admitted = 0, skipped = 0;
	};

	/** @brief Tracks frame timing and requests adaptive workload stage changes. */
	struct FrameRateController
	{
		/** @brief Fast and slow frame-time filter constants in milliseconds. */
		static constexpr double kFastMs = 150.0, kSlowMs = 1000.0;
		/** @brief Escalation and severe overload thresholds in milliseconds. */
		static constexpr double kEscalationMs = 150.0, kSevereMs = 75.0;
		/** @brief Recovery dwell and step intervals in milliseconds. */
		static constexpr double kRecoveryMs = 1500.0, kRecoveryStepMs = 500.0;
		/** @brief Time a recovery must hold to count as kept, and the longest wait after ones that did not. */
		static constexpr double kRecoveryHoldMs = 10000.0, kMaximumRecoveryMs = 30000.0;
		/** @brief Time in milliseconds to apply one workload stage. */
		static constexpr double kApplyStepMs = 100.0;
		double fastMs = 0, slowMs = 0, fps = 0, applied = 0;
		double belowMs = 0, aboveMs = 0, recoveryStepMs = 0;
		double recoveryWaitMs = kRecoveryMs, recoveryHoldMs = 0;
		unsigned stage = 0, requestedStage = 0, overloadSamples = 0;

		/** @brief Clears timing history without changing the last safe workload. */
		void ResetTiming()
		{
			fastMs = slowMs = fps = belowMs = aboveMs = recoveryStepMs = recoveryHoldMs = 0;
			recoveryWaitMs = kRecoveryMs;
			overloadSamples = 0;
		}

		/** @brief Samples one frame time and updates the requested workload stage. */
		void Sample(double ms, int target)
		{
			if (!std::isfinite(ms) || ms <= 0 || target <= 0)
				return;
			if (ms > 500.0) {
				ResetTiming();
				return;
			}
			const double targetMs = 1000.0 / double(target);
			const double dt = std::min(ms, 50.0);
			const double value = std::min(ms, std::max(targetMs * 2.0, fastMs * 1.5));
			const auto filter = [dt, value](double old, double time) {
				return old > 0 ? old + (value - old) * -std::expm1(-dt / time) : value;
			};
			fastMs = filter(fastMs, kFastMs);
			slowMs = filter(slowMs, kSlowMs);
			fps = 1000.0 / fastMs;
			const bool overloaded = fastMs > targetMs / kOverloadFpsFraction && value > targetMs / kOverloadFpsFraction;
			const bool severe = fastMs > targetMs * kSevereOverloadFrameScale && value > targetMs * kSevereOverloadFrameScale;
			if (recoveryHoldMs > 0 && (recoveryHoldMs -= dt) <= 0)
				recoveryWaitMs = kRecoveryMs;
			if (overloaded) {
				aboveMs = recoveryStepMs = 0;
				belowMs += dt;
				++overloadSamples;
				if (overloadSamples >= 2 && belowMs >= (severe ? kSevereMs : kEscalationMs)) {
					requestedStage = std::min(requestedStage + 1u, kMaximumWorkloadStage);
					belowMs = 0;
					overloadSamples = 0;
					if (recoveryHoldMs > 0) {
						recoveryWaitMs = std::min(recoveryWaitMs * 2.0, kMaximumRecoveryMs);
						recoveryHoldMs = 0;
					}
				}
			} else {
				belowMs = 0;
				overloadSamples = 0;
				if (fastMs <= targetMs * kRecoveryFrameScale && slowMs <= targetMs * kRecoveryFrameScale) {
					aboveMs += dt;
					recoveryStepMs += dt;
					if (aboveMs >= recoveryWaitMs && recoveryStepMs >= kRecoveryStepMs && requestedStage) {
						--requestedStage;
						recoveryStepMs = 0;
						recoveryHoldMs = kRecoveryHoldMs;
					}
				} else {
					aboveMs = recoveryStepMs = 0;
				}
			}
			const double desired = double(requestedStage);
			if (applied < desired)
				applied = std::min(desired, applied + dt / (severe ? kSevereMs : kApplyStepMs));
			else if (applied > desired && !overloaded)
				applied = std::max(desired, applied - dt / kRecoveryStepMs);
			while (stage < kMaximumWorkloadStage && applied >= double(stage + 1u) - 1e-9)
				++stage;
			while (stage && applied <= double(stage - 1u) + 1e-9)
				--stage;
		}
	};

	/** @brief Engine pressure used to reduce background workload. */
	struct EnginePressure
	{
		double cpuFraction = 0;
		bool compiling = false;
		unsigned requestedStage = 0;
	};

	/** @brief Snapshot of the adaptive budget's settings and observed state. */
	struct AdaptiveBudgetSnapshot
	{
		AdaptiveBudgetSettings settings;
		double fps = 0;
		unsigned stage = 0;
		uint64_t skippedLights = 0, skippedMovers = 0;
		std::array<EngineWorkCounter, kEngineWorkCount> engineWork{};
		double appliedPressure = 0, fastMs = 0, slowMs = 0;
		unsigned requestedStage = 0;
		EnginePressure enginePressure;
	};

	/** @brief Adjusts optional workload stages from observed frame time and engine pressure. */
	class AdaptiveWorkloadBudget
	{
	public:
		/** @brief Applies settings, clamping the target frame rate to the supported range. */
		void Configure(AdaptiveBudgetSettings value)
		{
			value.targetFps = std::clamp(value.targetFps, kMinTargetFps, kMaxTargetFps);
			std::scoped_lock lock(mutex);
			if (settings.enabled != value.enabled) {
				settings = value;
				ResetLocked();
			} else if (settings.targetFps != value.targetFps) {
				settings = value;
				controller.ResetTiming();
				haveFrame = false;
			}
		}

		/** @brief Resets the controller and counters to defaults. */
		void Reset()
		{
			std::scoped_lock lock(mutex);
			ResetLocked();
		}

		/** @brief Clears observation history after a frame gap without restoring workload. */
		void PauseTiming()
		{
			std::scoped_lock lock(mutex);
			if (haveFrame) {
				haveFrame = false;
				controller.ResetTiming();
				InvalidateObservations();
			}
		}

		/** @brief Filters engine CPU pressure for background work admission. */
		EnginePressure ObserveEnginePressure(double cpu, bool compiling, double elapsedMs)
		{
			std::scoped_lock lock(mutex);
			if (std::isfinite(cpu) && std::isfinite(elapsedMs) && elapsedMs > 0) {
				cpu = std::clamp(cpu, 0.0, 1.0);
				const double time = cpu > enginePressure.cpuFraction ? 150.0 : 750.0;
				enginePressure.cpuFraction += (cpu - enginePressure.cpuFraction) * -std::expm1(-std::min(elapsedMs, 250.0) / time);
			}
			enginePressure.compiling = compiling;
			enginePressure.requestedStage = controller.requestedStage;
			return enginePressure;
		}

		/** @brief Samples one engine-rendered frame and publishes the current workload stage. */
		void ObserveFrame(uint32_t frame, int64_t tick, int64_t frequency)
		{
			std::scoped_lock lock(mutex);
			if (!settings.enabled || frequency <= 0)
				return;
			if (haveFrame && frame == lastFrame)
				return;
			if (haveFrame && frame - lastFrame == 1u && tick > lastTick) {
				const double ms = double(tick - lastTick) * 1000.0 / double(frequency);
				controller.Sample(ms, settings.targetFps);
			} else {
				controller.ResetTiming();
			}
			lastFrame = frame;
			lastTick = tick;
			haveFrame = true;
			stage.store(controller.stage, std::memory_order_relaxed);
			applied.store(controller.applied, std::memory_order_relaxed);
			enginePressure.requestedStage = controller.requestedStage;
		}

		/** @brief Returns the current adaptive workload stage. */
		unsigned Stage() const { return stage.load(std::memory_order_relaxed); }
		/** @brief Returns the current fractional workload pressure. */
		double AppliedPressure() const { return applied.load(std::memory_order_relaxed); }
		/** @brief Adds skipped light updates to the counter. */
		void RecordSkippedLights(uint64_t count) { skippedLights.fetch_add(count, std::memory_order_relaxed); }
		/** @brief Counts one skipped mover update. */
		void RecordSkippedMover() { skippedMovers.fetch_add(1, std::memory_order_relaxed); }

		/** @brief Returns the observation epoch used to invalidate caches. */
		uint64_t ObservationEpoch() const { return observationEpoch.load(std::memory_order_acquire); }
		/** @brief Advances the observation epoch. */
		void InvalidateObservations() { observationEpoch.fetch_add(1, std::memory_order_acq_rel); }

		/** @brief Reports whether engine work is due and counts the admission decision. */
		bool AdmitEngineWork(EngineWork kind, uint64_t identity, uint32_t frame, uint32_t lastUpdate,
			double distance, bool excluded, bool required)
		{
			const auto i = static_cast<size_t>(kind);
			if (i >= kEngineWorkCount)
				return true;
			const bool admit = required || UpdateDue(frame, identity, EngineWorkInterval(kind, Stage(), distance, excluded), lastUpdate);
			(admit ? admittedWork[i] : skippedWork[i]).fetch_add(1, std::memory_order_relaxed);
			return admit;
		}

		/** @brief Returns a thread-safe snapshot of the current budget state. */
		AdaptiveBudgetSnapshot Snapshot() const
		{
			std::scoped_lock lock(mutex);
			AdaptiveBudgetSnapshot result{ settings, controller.fps, controller.stage, skippedLights.load(std::memory_order_relaxed),
				skippedMovers.load(std::memory_order_relaxed) };
			for (size_t i = 0; i < kEngineWorkCount; ++i)
				result.engineWork[i] = { admittedWork[i].load(std::memory_order_relaxed), skippedWork[i].load(std::memory_order_relaxed) };
			result.appliedPressure = controller.applied;
			result.fastMs = controller.fastMs;
			result.slowMs = controller.slowMs;
			result.requestedStage = controller.requestedStage;
			result.enginePressure = enginePressure;
			return result;
		}

	private:
		void ResetLocked()
		{
			controller = {};
			haveFrame = false;
			stage.store(0, std::memory_order_relaxed);
			applied.store(0, std::memory_order_relaxed);
			enginePressure.requestedStage = 0;
			skippedLights.store(0, std::memory_order_relaxed);
			skippedMovers.store(0, std::memory_order_relaxed);
			InvalidateObservations();
			for (size_t i = 0; i < kEngineWorkCount; ++i) {
				admittedWork[i].store(0, std::memory_order_relaxed);
				skippedWork[i].store(0, std::memory_order_relaxed);
			}
		}

		mutable std::mutex mutex;
		AdaptiveBudgetSettings settings;
		FrameRateController controller;
		EnginePressure enginePressure;
		bool haveFrame = false;
		uint32_t lastFrame = 0;
		int64_t lastTick = 0;
		std::atomic<unsigned> stage{ 0 };
		std::atomic<double> applied{ 0 };
		std::atomic<uint64_t> skippedLights{ 0 }, skippedMovers{ 0 }, observationEpoch{ 1 };
		std::array<std::atomic<uint64_t>, kEngineWorkCount> admittedWork{}, skippedWork{};
	};

	/** @brief Returns the process-wide adaptive workload budget. */
	inline AdaptiveWorkloadBudget& WorkloadBudget()
	{
		static AdaptiveWorkloadBudget budget;
		return budget;
	}
}
