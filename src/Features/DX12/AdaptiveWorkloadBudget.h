#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <mutex>

namespace DX12
{
	struct AdaptiveBudgetSettings
	{
		bool enabled = true;
		int targetFps = 60;
	};

	inline constexpr unsigned kMaximumWorkloadStage = 8;
	inline constexpr float kDistantLightUnits = 2048.0f;
	inline constexpr float kFurthestLightUnits = 4096.0f;
	inline constexpr float kSignificantMoverUnits = 16.0f;

	inline unsigned LightUpdateInterval(unsigned stage, float distanceSquared)
	{
		return stage && distanceSquared >= kFurthestLightUnits * kFurthestLightUnits ? 2u : 1u;
	}

	// Animated characters are deadline-critical at every workload stage.
	inline constexpr unsigned CharacterUpdateInterval(unsigned, bool)
	{
		return 1u;
	}

	inline constexpr uint32_t kMaximumCharacterPoseAge = 1u;

	inline unsigned MoverUpdateInterval(unsigned stage, float distanceSquared)
	{
		return stage >= 6 && distanceSquared >= kDistantLightUnits * kDistantLightUnits ? 1u << std::min(stage - 5, 3u) : 1u;
	}

	// Protect lights whose effective influence reaches the player's nearby region.
	inline double LightInfluenceDistance(double dx, double dy, double dz, double radius)
	{
		if (!std::isfinite(dx) || !std::isfinite(dy) || !std::isfinite(dz) || !std::isfinite(radius) || radius < 0)
			return 0.0;
		const double distance = std::sqrt(dx * dx + dy * dy + dz * dz);
		return std::isfinite(distance) ? std::max(0.0, distance - radius) : 0.0;
	}

	inline size_t LightExclusionCount(unsigned stage, size_t eligible)
	{
		if (stage < 2)
			return 0;
		const size_t quarters = std::min(stage - 1, 4u);
		return (eligible / 4) * quarters + ((eligible % 4) * quarters + 3) / 4;
	}

	// Preserve integer-stage endpoints while applying fractional light admission between them.
	inline size_t AppliedLightExclusionCount(double pressure, size_t eligible)
	{
		if (!std::isfinite(pressure) || pressure <= 1.0 || !eligible)
			return 0;
		if (pressure >= 5.0)
			return eligible;
		return std::min(eligible, size_t(std::ceil(double(eligible) * (pressure - 1.0) / 4.0)));
	}

	inline bool UpdateDue(uint32_t frame, uint64_t identity, unsigned interval, uint32_t lastUpdate)
	{
		if (interval <= 1 || frame - lastUpdate >= interval)
			return true;
		identity ^= identity >> 17;
		identity ^= identity >> 7;
		identity ^= identity >> 4;
		return (uint64_t(frame) + identity) % interval == 0;
	}

	enum class EngineWork : size_t
	{
		LiveLight,
		PreparedLight,
		RigidRefresh,
		RenderObservation,
		PredictiveCapture,
		Count
	};
	inline constexpr size_t kEngineWorkCount = static_cast<size_t>(EngineWork::Count);
	inline constexpr std::array<const char*, kEngineWorkCount> kEngineWorkNames{
		"Live light", "Prepared light", "Rigid refresh", "Render observation", "Predictive capture"
	};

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

	struct EngineWorkCounter
	{
		uint64_t admitted = 0, skipped = 0;
	};

	struct FrameRateController
	{
		static constexpr double kFastMs = 150.0, kSlowMs = 1000.0;
		static constexpr double kEscalationMs = 150.0, kSevereMs = 75.0;
		static constexpr double kRecoveryMs = 1500.0, kRecoveryStepMs = 500.0;
		static constexpr double kApplyStepMs = 100.0;
		double fastMs = 0, slowMs = 0, fps = 0, applied = 0;
		double belowMs = 0, aboveMs = 0, recoveryStepMs = 0;
		unsigned stage = 0, requestedStage = 0, overloadSamples = 0;

		// A timing discontinuity discards evidence, not the last safe workload.
		void ResetTiming()
		{
			fastMs = slowMs = fps = belowMs = aboveMs = recoveryStepMs = 0;
			overloadSamples = 0;
		}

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
			// Limit isolated spikes in the control signal without changing the engine clock.
			const double value = std::min(ms, std::max(targetMs * 2.0, fastMs * 1.5));
			const auto filter = [dt, value](double old, double time) {
				return old > 0 ? old + (value - old) * -std::expm1(-dt / time) : value;
			};
			fastMs = filter(fastMs, kFastMs);
			slowMs = filter(slowMs, kSlowMs);
			fps = 1000.0 / fastMs;
			const bool overloaded = fastMs > targetMs / 0.95 && value > targetMs / 0.95;
			const bool severe = fastMs > targetMs * 1.30 && value > targetMs * 1.30;
			if (overloaded) {
				aboveMs = recoveryStepMs = 0;
				belowMs += dt;
				++overloadSamples;
				if (overloadSamples >= 2 && belowMs >= (severe ? kSevereMs : kEscalationMs)) {
					requestedStage = std::min(requestedStage + 1u, kMaximumWorkloadStage);
					belowMs = 0;
					overloadSamples = 0;
				}
			} else {
				belowMs = 0;
				overloadSamples = 0;
				// The fast and slow filters must agree before workload can return.
				if (fastMs <= targetMs * 1.001 && slowMs <= targetMs * 1.001) {
					aboveMs += dt;
					recoveryStepMs += dt;
					if (aboveMs >= kRecoveryMs && recoveryStepMs >= kRecoveryStepMs && requestedStage) {
						--requestedStage;
						recoveryStepMs = 0;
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
			// Discrete consumers advance only at completed stage boundaries.
			while (stage < kMaximumWorkloadStage && applied >= double(stage + 1u) - 1e-9)
				++stage;
			while (stage && applied <= double(stage - 1u) + 1e-9)
				--stage;
		}
	};

	struct EnginePressure
	{
		double cpuFraction = 0;
		bool compiling = false;
		unsigned requestedStage = 0;
	};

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

	class AdaptiveWorkloadBudget
	{
	public:
		void Configure(AdaptiveBudgetSettings value)
		{
			value.targetFps = std::clamp(value.targetFps, 30, 165);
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

		void Reset()
		{
			std::scoped_lock lock(mutex);
			ResetLocked();
		}

		// Loading and menu gaps invalidate observation history without restoring optional workload.
		void PauseTiming()
		{
			std::scoped_lock lock(mutex);
			if (haveFrame) {
				haveFrame = false;
				controller.ResetTiming();
				InvalidateObservations();
			}
		}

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

		// Accept a single engine-rendered frame marker; generated presents cannot add samples.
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

		unsigned Stage() const { return stage.load(std::memory_order_relaxed); }
		double AppliedPressure() const { return applied.load(std::memory_order_relaxed); }
		void RecordSkippedLights(uint64_t count) { skippedLights.fetch_add(count, std::memory_order_relaxed); }
		void RecordSkippedMover() { skippedMovers.fetch_add(1, std::memory_order_relaxed); }

		uint64_t ObservationEpoch() const { return observationEpoch.load(std::memory_order_acquire); }
		void InvalidateObservations() { observationEpoch.fetch_add(1, std::memory_order_acq_rel); }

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

	inline AdaptiveWorkloadBudget& WorkloadBudget()
	{
		static AdaptiveWorkloadBudget budget;
		return budget;
	}
}
