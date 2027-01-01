#pragma once

#include "PerfUtils.h"

#include <array>
#include <format>
#include <string>
#include <utility>

/** @brief Splits one shader task's wall time into named steps, so a stall names the call it happened in. */
namespace Util::ShaderTaskSteps
{
	enum class Step
	{
		SharedWait,
		CacheLoad,
		Preprocess,
		Compile,
		Reflect,
		DriverCreate,
		Count
	};

	inline constexpr std::array<const char*, static_cast<size_t>(Step::Count)> kStepNames{
		"shared_wait", "cache_load", "preprocess", "compile", "reflect", "driver_create"
	};

	/** @brief Milliseconds per step; time in a nested step counts only for the inner one. */
	struct Times
	{
		std::array<double, static_cast<size_t>(Step::Count)> ms{};

		double operator[](Step a_step) const { return ms[static_cast<size_t>(a_step)]; }

		/** @brief Lists every step as "name=ms", in order. */
		std::string ToString() const
		{
			std::string text;
			for (size_t i = 0; i < ms.size(); ++i)
				text += std::format("{}{}={:.0f}ms", i ? " " : "", kStepNames[i], ms[i]);
			return text;
		}
	};

	/** @brief Collects the steps that run on this thread while it is alive. */
	class Recorder
	{
	public:
		Recorder() :
			previous(std::exchange(current, this)) {}
		~Recorder() { current = previous; }
		Recorder(const Recorder&) = delete;
		Recorder& operator=(const Recorder&) = delete;

		const Times& GetTimes() const { return times; }

	private:
		friend class ScopedStep;
		static inline thread_local Recorder* current = nullptr;

		Times times;
		double nestedMs = 0.0;
		Recorder* previous;
	};

	/** @brief Adds its lifetime to one step of the active recorder; does nothing without one. */
	class ScopedStep
	{
	public:
		explicit ScopedStep(Step a_step) :
			recorder(Recorder::current), step(a_step)
		{
			if (recorder) {
				outerNestedMs = std::exchange(recorder->nestedMs, 0.0);
				startQpc = GetQpcTicks();
			}
		}
		~ScopedStep()
		{
			if (!recorder)
				return;
			const double elapsedMs = QpcElapsedUs(startQpc, GetQpcTicks(), GetQpcFrequency()) / 1000.0;
			recorder->times.ms[static_cast<size_t>(step)] += elapsedMs - recorder->nestedMs;
			recorder->nestedMs = outerNestedMs + elapsedMs;
		}
		ScopedStep(const ScopedStep&) = delete;
		ScopedStep& operator=(const ScopedStep&) = delete;

	private:
		Recorder* recorder;
		Step step;
		int64_t startQpc = 0;
		double outerNestedMs = 0.0;
	};

	/** @brief Runs a_work as one step and returns its result. */
	template <typename Work>
	decltype(auto) Timed(Step a_step, Work&& a_work)
	{
		const ScopedStep scope(a_step);
		return std::forward<Work>(a_work)();
	}
}
