#pragma once

#include <cstddef>
#include <exception>
#include <mutex>
#include <vector>

namespace WaterCacheBuild
{
	/** Reports exactly one outcome even when a detached worldspace task throws. */
	template <class Build, class Finish>
	void RunTask(Build&& build, Finish&& finish)
	{
		bool success;
		try {
			success = build();
		} catch (const std::exception& e) {
			finish(false, e.what());
			return;
		} catch (...) {
			finish(false, "unknown exception");
			return;
		}
		finish(success, nullptr);
	}

	/** Borrows the engine's thread-specific readers for one worldspace build. */
	template <class FileArray>
	class FileReaders
	{
	public:
		explicit FileReaders(const FileArray* files) :
			sources(files), readers(files ? files->size() : 0) {}

		/** Number of sources in load order, including unopened files. */
		[[nodiscard]] std::size_t size() const noexcept { return readers.size(); }

		/** Opens a source on first use, leaving subsequent cell seeks independent. */
		typename FileArray::value_type operator[](std::size_t index)
		{
			auto& reader = readers[index];
			if (!reader) {
				if (auto* source = sources->data()[index]) {
					// Duplicate inserts into the source file's shared thread map without locking.
					std::scoped_lock lock(duplicateMutex);
					reader = source->Duplicate();
				}
			}
			return reader;
		}

	private:
		inline static std::mutex duplicateMutex;
		const FileArray* sources;
		std::vector<typename FileArray::value_type> readers;
	};
}
