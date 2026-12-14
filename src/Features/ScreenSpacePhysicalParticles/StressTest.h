#pragma once

#include <cstdint>
#include <string_view>

namespace ScreenSpacePhysicalParticles::Core
{
	class ParticleRuntime;
}

namespace ScreenSpacePhysicalParticles::StressTest
{
	/** @brief Registers the devbench stress-test commands. */
	void InstallDevBench();

	/** @brief Starts the benchmark, or stops a running one. */
	void Toggle(Core::ParticleRuntime& a_runtime);

	/** @brief Aborts the current run because the game is resetting. */
	void RequestStopForGameReset() noexcept;

	/** @brief Injects this frame's benchmark particles before simulation runs. */
	void UpdateBeforeFrame(Core::ParticleRuntime& a_runtime, float a_deltaTime);

	/** @brief Samples the finished frame and advances the run's clock. */
	void UpdateAfterFrame(const Core::ParticleRuntime& a_runtime);

	/** @brief True while a benchmark is running. */
	[[nodiscard]] bool Running() noexcept;
	/** @brief True while the run is paused or the runtime is not ready to submit. */
	[[nodiscard]] bool Waiting(const Core::ParticleRuntime& a_runtime) noexcept;
	/** @brief Configured run length in seconds. */
	[[nodiscard]] float DurationSeconds() noexcept;
	/** @brief Benchmark time elapsed so far in seconds. */
	[[nodiscard]] float ElapsedSeconds() noexcept;
	/** @brief Runtime frames submitted during the run. */
	[[nodiscard]] std::uint64_t RuntimeFrames() noexcept;
	/** @brief Profiler frames sampled during the run. */
	[[nodiscard]] std::uint64_t ProfilerSamples() noexcept;
	/** @brief Formatted result line of the last completed run. */
	[[nodiscard]] std::string_view LastResult() noexcept;
}
