#pragma once

#include "PerfUtils.h"

#include <optional>
#include <unordered_map>

namespace Util
{
	/// Display state for one uninterrupted batch of shader work.
	struct ShaderBatchProgress
	{
		int64_t startQpc = 0;
		bool compiling = false;
		bool standaloneCompiling = false;

		/// Called before counting a new job, while the queue lock is held.
		void Enqueue(int64_t a_now, bool a_matrixPending, bool a_standalonePending)
		{
			if (!a_standalonePending) {
				standaloneCompiling = false;
				if (!a_matrixPending) {
					startQpc = a_now;
					compiling = false;
				}
			}
		}

		/// Only source compilation advances the label, including for mixed batches.
		void MarkCompile(bool a_standalone)
		{
			compiling = true;
			standaloneCompiling |= a_standalone;
		}

		/// Elapsed wall time includes cache lookups before the first compile.
		double ElapsedMs(int64_t a_now, int64_t a_frequency) const
		{
			return QpcElapsedUs(startQpc, a_now, a_frequency) / 1000.0;
		}
	};

	/// Predict wall time from per-permutation CI worker time and matched local compiler calls.
	class ShaderCompileEstimate
	{
	public:
		/// One pending permutation or standalone request.
		struct Job
		{
			std::optional<double> ciMs;  ///< Missing for unknown jobs, zero for CI duplicates.
			int64_t startQpc = 0;        ///< Dispatch time, zero while queued.
			int64_t enqueuedQpc = 0;     ///< Distinguishes replacements after a scoped eviction.
		};

		/// Pending work protected by the compilation mutex.
		using Queue = std::unordered_map<size_t, Job>;
		Queue matrix;      ///< Keyed by shader task ID.
		Queue standalone;  ///< Keyed by standalone request number.

		/// Only successful source compiles provide a machine-speed sample.
		void Compiled(size_t a_id, double a_localMs)
		{
			auto job = matrix.extract(a_id);
			if (!job || !job.mapped().ciMs || a_localMs <= 0.0)
				return;
			const double ciMs = *job.mapped().ciMs;
			compiledMs += ciMs;
			if (ciMs >= kMinSampleMs)
				ratios.push_back(static_cast<float>(a_localMs / ciMs));
		}

		/// A successful task still pending here reused bytecode instead of invoking the compiler.
		void Complete(size_t a_id, int64_t a_enqueuedQpc, bool a_success)
		{
			const auto job = matrix.find(a_id);
			if (job == matrix.end() || job->second.enqueuedQpc != a_enqueuedQpc)
				return;
			if (a_success)
				reusedMs += job->second.ciMs.value_or(0.0);
			matrix.erase(job);
		}

		/// Keep jobs queued before the new session's first source compile.
		void ResetCalibration()
		{
			ratios.clear();
			compiledMs = reusedMs = 0.0;
			nextUpdate = 0;
		}

		/// Refresh at the clock's display resolution, accounting for parallel work already underway.
		double RemainingMs(int64_t a_now, int64_t a_frequency, size_t a_workers)
		{
			const size_t pending = matrix.size() + standalone.size();
			if (ratios.size() < kMinMatches || !pending || !a_workers)
				return 0.0;
			if (QpcDeadlinePending(a_now, nextUpdate) && workers == a_workers)
				return remainingMs;
			nextUpdate = a_now + a_frequency;
			workers = a_workers;

			const double scale = Median(ratios);
			const double compileShare = compiledMs / (compiledMs + reusedMs);
			size_t matched = 0;
			double total = 0.0;
			double longest = 0.0;
			for (const auto* queue : { &matrix, &standalone }) {
				for (const auto& [id, job] : *queue) {
					if (!job.ciMs)
						continue;
					++matched;
					const double elapsed = QpcElapsedUs(job.startQpc, a_now, a_frequency) / 1000.0;
					const double share = queue == &matrix && !job.startQpc ? compileShare : 1.0;
					const double cost = std::max(0.0, *job.ciMs * scale * share - elapsed);
					total += cost;
					longest = std::max(longest, cost);
				}
			}
			remainingMs = matched >= kMinCoverage * pending ?
			                  std::max(longest, total * pending / matched / workers) :
			                  0.0;
			return remainingMs;
		}

	private:
		static constexpr size_t kMinMatches = 3;
		static constexpr double kMinSampleMs = 1000.0;
		static constexpr double kMinCoverage = 0.9;
		std::vector<float> ratios;
		double compiledMs = 0.0;
		double reusedMs = 0.0;
		double remainingMs = 0.0;
		int64_t nextUpdate = 0;
		size_t workers = 0;
	};
}
