#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <mutex>

namespace DX12
{
	struct AdaptiveBudgetSettings
	{
		bool enabled = true;
		float cpuMs = 2.0f, gpuMs = 3.0f;
	};

	inline float ValidBudget(float value, float fallback, float maximum)
	{
		return std::isfinite(value) ? std::clamp(value, 0.5f, maximum) : fallback;
	}

	struct BudgetFeedback
	{
		double ema = 0.0, scale = 1.0;
		unsigned quietWindows = 0;
		bool sampled = false;

		void Update(double cost, double target)
		{
			if (!std::isfinite(cost) || cost < 0 || target <= 0)
				return;
			ema = sampled ? ema + (cost - ema) * (2.0 / 17.0) : cost;
			sampled = true;
			if (cost > target || ema > target) {
				scale = std::max(0.10, scale * 0.80);
				quietWindows = 0;
			} else if (ema < target * 0.90 && cost < target * 0.90) {
				if (++quietWindows >= 30) {
					scale = std::min(1.0, scale + 0.05);
					quietWindows = 0;
				}
			} else {
				quietWindows = 0;
			}
		}
	};

	enum class BudgetGpuLane : size_t { Shadow, Acceleration, StaticGuide, Count };

	struct AdaptiveBudgetSnapshot
	{
		AdaptiveBudgetSettings settings;
		double cpuScale = 1.0, gpuScale = 1.0;
		double captureMs = 0.0, workerMs = 0.0, gpuMs = 0.0, shadowMs = 0.0;
		bool gpuSampled = false;
	};

	class AdaptiveWorkloadBudget
	{
	public:
		void Configure(AdaptiveBudgetSettings value)
		{
			value.cpuMs = ValidBudget(value.cpuMs, 2.0f, 10.0f);
			value.gpuMs = ValidBudget(value.gpuMs, 3.0f, 15.0f);
			std::scoped_lock lock(mutex);
			if (state.settings.enabled != value.enabled || state.settings.cpuMs != value.cpuMs || state.settings.gpuMs != value.gpuMs) {
				cpu = {};
				gpu = {};
				gpuWork = {};
				gpuSamples = {};
				gpuPrediction = {};
				gpuReservations = {};
				lastReservationWindow = {};
				reservedMs = 0;
				window = 0;
				state = {};
				state.settings = value;
			}
		}

		AdaptiveBudgetSnapshot Snapshot() const
		{
			std::scoped_lock lock(mutex);
			return state;
		}

		void RecordGpu(BudgetGpuLane lane, double ms)
		{
			if (!std::isfinite(ms) || ms < 0 || lane >= BudgetGpuLane::Count)
				return;
			std::scoped_lock lock(mutex);
			if (state.settings.enabled) {
				const auto i = static_cast<size_t>(lane);
				gpuWork[i] += ms;
				gpuSamples[i] = true;
				gpuPrediction[i] = gpuPrediction[i] > 0 ? gpuPrediction[i] * 0.8 + ms * 0.2 : ms;
			}
		}

		// Reserve optional GPU work before command recording; one required batch per window guarantees scene progress.
		bool TryReserveGpu(BudgetGpuLane lane, bool requiredProgress = false)
		{
			if (lane == BudgetGpuLane::Shadow || lane >= BudgetGpuLane::Count)
				return true;
			std::scoped_lock lock(mutex);
			if (!state.settings.enabled || !window)
				return true;
			const auto i = static_cast<size_t>(lane);
			const double predicted = std::max(0.10, gpuPrediction[i]);
			const double limit = std::max(0.0, state.settings.gpuMs * loadingMultiplier - state.shadowMs) * state.gpuScale;
			const bool aged = window - lastReservationWindow[i] >= 120;
			if (reservedMs + predicted > limit && !((requiredProgress || aged) && !gpuReservations[i]))
				return false;
			reservedMs += predicted;
			++gpuReservations[i];
			lastReservationWindow[i] = window;
			return true;
		}

		AdaptiveBudgetSnapshot Advance(double captureMs, double workerMs, bool loading)
		{
			std::scoped_lock lock(mutex);
			state.captureMs = captureMs;
			state.workerMs = workerMs;
			if (!state.settings.enabled)
				return state;
			const double multiplier = loading ? 2.0 : 1.0;
			loadingMultiplier = multiplier;
			++window;
			reservedMs = 0;
			gpuReservations = {};
			cpu.Update(captureMs + workerMs, state.settings.cpuMs * multiplier);
			state.cpuScale = cpu.scale;
			const auto shadow = static_cast<size_t>(BudgetGpuLane::Shadow);
			const auto acceleration = static_cast<size_t>(BudgetGpuLane::Acceleration);
			const auto guide = static_cast<size_t>(BudgetGpuLane::StaticGuide);
			if (gpuSamples[shadow]) {
				state.shadowMs = state.gpuSampled ? state.shadowMs + (gpuWork[shadow] - state.shadowMs) * (2.0 / 17.0) : gpuWork[shadow];
				state.gpuSampled = true;
			} else if (loading) {
				state.shadowMs = 0.0;
				state.gpuSampled = false;
			}
			// Distinct queues may overlap; report the busiest sampled queue and conservatively reserve shadow headroom for optional work.
			if (gpuSamples[shadow] || gpuSamples[acceleration] || gpuSamples[guide]) {
				state.gpuMs = std::max({ gpuWork[shadow], gpuWork[acceleration], gpuWork[guide] });
				const double optional = gpuWork[acceleration] + gpuWork[guide];
				gpu.Update(std::max(gpuWork[shadow], state.shadowMs) + optional, state.settings.gpuMs * multiplier);
				state.gpuScale = gpu.scale;
			}
			gpuWork = {};
			gpuSamples = {};
			return state;
		}

	private:
		mutable std::mutex mutex;
		AdaptiveBudgetSnapshot state;
		BudgetFeedback cpu, gpu;
		std::array<double, static_cast<size_t>(BudgetGpuLane::Count)> gpuWork{};
		std::array<bool, static_cast<size_t>(BudgetGpuLane::Count)> gpuSamples{};
		std::array<double, static_cast<size_t>(BudgetGpuLane::Count)> gpuPrediction{};
		std::array<unsigned, static_cast<size_t>(BudgetGpuLane::Count)> gpuReservations{};
		std::array<uint64_t, static_cast<size_t>(BudgetGpuLane::Count)> lastReservationWindow{};
		uint64_t window = 0;
		double reservedMs = 0.0, loadingMultiplier = 1.0;
	};

	inline AdaptiveWorkloadBudget& WorkloadBudget()
	{
		static AdaptiveWorkloadBudget budget;
		return budget;
	}

	inline uint64_t AdaptiveGpuBatchBytes(uint64_t bytes, double scale)
	{
		return std::max(uint64_t{ 1 }, static_cast<uint64_t>(double(bytes) * std::clamp(scale, 0.10, 1.0)));
	}

	inline uint32_t AdaptiveGuideInterval(uint32_t interval, double scale)
	{
		return static_cast<uint32_t>(std::ceil(double(interval) / std::clamp(scale, 0.10, 1.0)));
	}
}
