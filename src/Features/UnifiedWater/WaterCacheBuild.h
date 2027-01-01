#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <exception>
#include <format>
#include <mutex>
#include <stdexcept>
#include <string_view>
#include <vector>

#include "Utils/StringUtils.h"

namespace WaterCacheBuild
{
	/** Skyrim reads a stored cell water height from here up as "use the worldspace's height". */
	constexpr float kUseWorldWaterHeight = 2147483600.0f;

	/** Returns the water height Skyrim uses for a cell. */
	constexpr float ResolveWaterHeight(float cellHeight, float worldHeight)
	{
		return cellHeight < kUseWorldWaterHeight ? cellHeight : worldHeight;
	}

	/** Decides whether a cell can have distant water; without a landscape, its flags have to ask for it. */
	constexpr bool CanHaveDistantWater(bool hasLandscape, bool hasWater, bool noDistantWater)
	{
		return hasLandscape || (hasWater && !noDistantWater);
	}

	/** Decides whether a worldspace is the game's own, from the name of the plugin that defines it. */
	inline bool IsBaseGameWorld(std::string_view pluginName)
	{
		constexpr std::array<std::string_view, 5> kBaseGamePlugins{ "Skyrim.esm", "Update.esm", "Dawnguard.esm", "HearthFires.esm", "Dragonborn.esm" };
		return std::ranges::any_of(kBaseGamePlugins, [&](std::string_view baseGamePlugin) { return Util::IEquals(baseGamePlugin, pluginName); });
	}

	/** Decides whether tiles cover at least as many cells as the original distant water, a mesh with one square per cell. */
	constexpr bool CoversOriginalWater(std::uint32_t tileCells, std::uint32_t originalTriangles)
	{
		constexpr std::uint32_t kTrianglesPerSquare = 2;
		return tileCells * kTrianglesPerSquare >= originalTriangles;
	}

	/** Divides a worldspace into distant terrain chunks, counted from the corner cell in its .lod file. */
	struct TerrainGrid
	{
		std::int32_t originX{};
		std::int32_t originY{};

		/** Finds the chunk that holds a cell. */
		constexpr void GetChunk(std::int32_t lodLevel, std::int32_t x, std::int32_t y, std::int32_t& outX, std::int32_t& outY) const
		{
			x -= originX;
			y -= originY;
			outX = x >= 0 ? x / lodLevel : (x - (lodLevel - 1)) / lodLevel;
			outY = y >= 0 ? y / lodLevel : (y - (lodLevel - 1)) / lodLevel;
		}

		/** Finds the south-west cell of a chunk. */
		constexpr void GetBaseCell(std::int32_t lodLevel, std::int32_t chunkX, std::int32_t chunkY, std::int32_t& outX, std::int32_t& outY) const
		{
			outX = chunkX * lodLevel + originX;
			outY = chunkY * lodLevel + originY;
		}
	};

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

	/** Handles each item on its own and returns those that failed or threw, so one broken item cannot stop the rest. */
	template <class Item, class Handle, class ReportFailure>
	std::vector<Item> CollectFailures(const std::vector<Item>& items, Handle&& handle, ReportFailure&& reportFailure)
	{
		std::vector<Item> failures;
		for (const auto& item : items) {
			const auto finish = [&](bool success, const char* error) {
				if (success)
					return;
				failures.push_back(item);
				reportFailure(item, error);
			};
			RunTask([&] { return handle(item); }, finish);
		}
		return failures;
	}

	/** Borrows the engine's thread-specific readers for one worldspace build and closes the thread's copies afterwards. */
	template <class FileArray>
	class FileReaders
	{
	public:
		explicit FileReaders(const FileArray* files) :
			sources(files), readers(files ? files->size() : 0) {}

		FileReaders(const FileReaders&) = delete;
		FileReaders& operator=(const FileReaders&) = delete;

		~FileReaders()
		{
			std::scoped_lock lock(readerMutex);
			for (auto* file : readers) {
				const bool isThreadCopy = file && file->threadSafeParent;
				if (isThreadCopy)
					file->CloseTES(true);
			}
		}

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
					// OpenTES also reports success when an earlier open failed, so only good() reveals that failure
					if (file && !(file->file ? file->file->good() : file->OpenTES(RE::NiFile::OpenMode::kReadOnly, false)))
						throw std::runtime_error(std::format("{} cannot be opened", file->fileName));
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
