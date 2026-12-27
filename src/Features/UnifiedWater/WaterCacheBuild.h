#pragma once

#include <cstdint>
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

		/** Reads the winning cell and its first available landscape in reverse load order. */
		template <class World, class ReadWater, class ReadLand>
		bool ReadCell(World* worldSpace, std::int32_t x, std::int32_t y, ReadWater&& readWater, ReadLand&& readLand)
		{
			// Duplicate updates the source's thread map and shares Skyrim's last record type with all seeks.
			std::scoped_lock lock(readerMutex);
			bool foundWaterData = false;
			// Search through the files in reverse load order to find the cell and read the water height and waterForm FormID
			for (auto fileIndex = readers.size(); fileIndex > 0; --fileIndex) {
				auto& file = readers[fileIndex - 1];
				if (!file) {
					if (auto* source = sources->data()[fileIndex - 1])
						file = source->Duplicate();
				}
				if (!file || !file->SeekCell(worldSpace, x, y))
					continue;

				if (!foundWaterData) {
					readWater(file);
					foundWaterData = true;
				}
				if (file->SeekLandscapeForCurrentCell()) {
					readLand(file);
					return true;
				}
			}
			return false;
		}

	private:
		inline static std::mutex readerMutex;
		const FileArray* sources;
		std::vector<typename FileArray::value_type> readers;
	};
}
