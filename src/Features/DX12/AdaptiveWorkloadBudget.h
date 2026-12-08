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

	inline bool UpdateDue(uint32_t frame, uint64_t identity, unsigned interval, uint32_t lastUpdate)
	{
		if (interval <= 1 || frame - lastUpdate >= interval)
			return true;
		identity ^= identity >> 17;
		identity ^= identity >> 7;
		identity ^= identity >> 4;
		return (uint64_t(frame) + identity) % interval == 0;
	}

	enum class EngineWork : size_t { LiveLight, PreparedLight, RigidRefresh, RenderObservation, PredictiveCapture, Count };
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
			return distance >= kFurthestLightUnits ? 2u : 1u;
		case EngineWork::RigidRefresh:
		case EngineWork::RenderObservation:
			return stage >= 6 && std::isfinite(distance) && distance >= kDistantLightUnits ? 1u << std::min(stage - 5, 3u) : 1u;
		case EngineWork::PredictiveCapture:
			return stage >= 2 ? 1u << std::min(stage - 1, 3u) : 1u;
		default:
			return 1u;
		}
	}

	struct EngineWorkCounter { uint64_t admitted = 0, skipped = 0; };

	struct FrameRateController
	{
		std::array<double, 16> samples{};
		size_t count = 0, cursor = 0;
		double sumMs = 0, fps = 0;
		unsigned stage = 0, below = 0, above = 0;

		void Sample(double ms, int target)
		{
			if (!std::isfinite(ms) || ms <= 0)
				return;
			sumMs -= samples[cursor];
			samples[cursor] = ms;
			sumMs += ms;
			cursor = (cursor + 1) % samples.size();
			count = std::min(count + 1, samples.size());
			fps = 1000.0 * double(count) / sumMs;
			if (count < samples.size())
				return;
			if (fps < double(target) * 0.95) {
				above = 0;
				if (++below >= 8) {
					stage = std::min(stage + 1, kMaximumWorkloadStage);
					below = 0;
				}
			} else if (fps >= double(target)) {
				below = 0;
				if (++above >= 60) {
					if (stage)
						--stage;
					above = 0;
				}
			} else {
				below = above = 0;
			}
		}
	};

	struct AdaptiveBudgetSnapshot
	{
		AdaptiveBudgetSettings settings;
		double fps = 0;
		unsigned stage = 0;
		uint64_t skippedLights = 0, skippedMovers = 0;
		std::array<EngineWorkCounter, kEngineWorkCount> engineWork{};
	};

	class AdaptiveWorkloadBudget
	{
	public:
		void Configure(AdaptiveBudgetSettings value)
		{
			value.targetFps = std::clamp(value.targetFps, 30, 165);
			std::scoped_lock lock(mutex);
			if (settings.enabled != value.enabled || settings.targetFps != value.targetFps) {
				settings = value;
				ResetLocked();
			}
		}

		void Reset()
		{
			std::scoped_lock lock(mutex);
			ResetLocked();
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
				if (ms <= 500.0)
					controller.Sample(ms, settings.targetFps);
				else
					controller = {};
			} else {
				controller = {};
			}
			lastFrame = frame;
			lastTick = tick;
			haveFrame = true;
			stage.store(controller.stage, std::memory_order_relaxed);
		}

		unsigned Stage() const { return stage.load(std::memory_order_relaxed); }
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
			return result;
		}

	private:
		void ResetLocked()
		{
			controller = {};
			haveFrame = false;
			stage.store(0, std::memory_order_relaxed);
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
		bool haveFrame = false;
		uint32_t lastFrame = 0;
		int64_t lastTick = 0;
		std::atomic<unsigned> stage{ 0 };
		std::atomic<uint64_t> skippedLights{ 0 }, skippedMovers{ 0 }, observationEpoch{ 1 };
		std::array<std::atomic<uint64_t>, kEngineWorkCount> admittedWork{}, skippedWork{};
	};

	inline AdaptiveWorkloadBudget& WorkloadBudget()
	{
		static AdaptiveWorkloadBudget budget;
		return budget;
	}
}
