namespace RE
{
	struct NiFile
	{
		enum class OpenMode
		{
			kReadOnly
		};
		bool isGood = true;
		bool good() const { return isGood; }
	};
}

#include "Features/UnifiedWater/WaterCacheBuild.h"

#include <BS_thread_pool.hpp>
#include <array>
#include <atomic>
#include <barrier>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <stdexcept>
#include <string>
#include <thread>

namespace
{
	RE::NiFile openStream;
	RE::NiFile failedStream{ false };
}

TEST_CASE("Detached water cache tasks report each outcome once", "[water][cache]")
{
	BS::thread_pool<> pool(2);
	std::atomic_uint completed{}, failed{};
	std::string reason;
	const auto queue = [&](auto build) {
		pool.detach_task([&, build] {
			WaterCacheBuild::RunTask(build, [&](bool success, const char* error) {
				if (error)
					reason = error;
				if (success)
					++completed;
				else
					++failed;
			});
		});
	};
	queue([] { return true; });
	queue([] { return false; });
	std::string expected;
	SECTION("Standard exception")
	{
		expected = "read failure";
		queue([]() -> bool { throw std::runtime_error("read failure"); });
	}
	SECTION("Unknown exception")
	{
		expected = "unknown exception";
		queue([]() -> bool { throw 1; });
	}
	pool.wait();
	CHECK(completed.load() == 1);
	CHECK(failed.load() == 2);
	CHECK(reason == expected);
}

TEST_CASE("One broken worldspace leaves the others usable", "[water][cache]")
{
	const std::vector<int> worlds{ 1, 2, 3, 4, 5 };
	std::vector<int> loaded;
	std::vector<std::string> errors;
	const auto missing = WaterCacheBuild::CollectFailures(
		worlds,
		[&](int world) {
			if (world == 2)
				return false;
			if (world == 3)
				throw std::runtime_error("bad bounds");
			if (world == 4)
				throw 4;
			loaded.push_back(world);
			return true;
		},
		[&](int, const char* error) { errors.emplace_back(error ? error : ""); });

	CHECK(loaded == std::vector{ 1, 5 });
	CHECK(missing == std::vector{ 2, 3, 4 });
	CHECK(errors == std::vector<std::string>{ "", "bad bounds", "unknown exception" });
}

TEST_CASE("Cells without their own water height use the worldspace's", "[water][cache]")
{
	constexpr float worldHeight = -14000.0f;
	CHECK(WaterCacheBuild::ResolveWaterHeight(-9408.0f, worldHeight) == -9408.0f);
	CHECK(WaterCacheBuild::ResolveWaterHeight(0.0f, worldHeight) == 0.0f);
	constexpr float largestOwnHeight = 2147483520.0f;
	constexpr float missingHeight = 3.402823466e+38f;
	CHECK(WaterCacheBuild::ResolveWaterHeight(largestOwnHeight, worldHeight) == largestOwnHeight);
	CHECK(WaterCacheBuild::ResolveWaterHeight(WaterCacheBuild::kUseWorldWaterHeight, worldHeight) == worldHeight);
	CHECK(WaterCacheBuild::ResolveWaterHeight(4294953216.0f, worldHeight) == worldHeight);
	CHECK(WaterCacheBuild::ResolveWaterHeight(missingHeight, worldHeight) == worldHeight);
}

TEST_CASE("Cells without a landscape need their flags to ask for distant water", "[water][cache]")
{
	using WaterCacheBuild::CanHaveDistantWater;
	CHECK(CanHaveDistantWater(false, true, false));
	CHECK_FALSE(CanHaveDistantWater(false, true, true));
	CHECK_FALSE(CanHaveDistantWater(false, false, false));
	CHECK_FALSE(CanHaveDistantWater(false, false, true));
	for (const bool hasWater : { false, true })
		for (const bool noDistantWater : { false, true })
			CHECK(CanHaveDistantWater(true, hasWater, noDistantWater));
}

TEST_CASE("Distant terrain chunks are counted from the worldspace's corner cell", "[water][cache]")
{
	constexpr std::array grids{
		WaterCacheBuild::TerrainGrid{ 0, 0 },
		WaterCacheBuild::TerrainGrid{ -96, -96 },
		WaterCacheBuild::TerrainGrid{ -50, -50 },
		WaterCacheBuild::TerrainGrid{ 0, -21 },
		WaterCacheBuild::TerrainGrid{ 3, 5 },
	};
	for (const auto& grid : grids) {
		for (const std::int32_t lodLevel : { 4, 8, 16, 32 }) {
			CAPTURE(grid.originX, grid.originY, lodLevel);
			std::int32_t chunkX, chunkY;
			grid.GetChunk(lodLevel, grid.originX, grid.originY, chunkX, chunkY);
			CHECK((chunkX == 0 && chunkY == 0));

			for (std::int32_t offset = -2 * lodLevel; offset <= 2 * lodLevel; ++offset) {
				const std::int32_t x = grid.originX + offset, y = grid.originY - offset;
				std::int32_t baseX, baseY;
				grid.GetChunk(lodLevel, x, y, chunkX, chunkY);
				grid.GetBaseCell(lodLevel, chunkX, chunkY, baseX, baseY);
				CAPTURE(x, y);
				CHECK((x >= baseX && x < baseX + lodLevel));
				CHECK((y >= baseY && y < baseY + lodLevel));
				CHECK((baseX - grid.originX) % lodLevel == 0);
				CHECK((baseY - grid.originY) % lodLevel == 0);
			}
		}
	}

	std::int32_t baseX, baseY, chunkX, chunkY;
	constexpr WaterCacheBuild::TerrainGrid apocrypha{ -50, -50 };
	apocrypha.GetChunk(4, -47, -46, chunkX, chunkY);
	apocrypha.GetBaseCell(4, chunkX, chunkY, baseX, baseY);
	CHECK((baseX == -50 && baseY == -46));
}

TEST_CASE("Only worldspaces defined by the game's own plugins count as base game", "[water][cache]")
{
	using WaterCacheBuild::IsBaseGameWorld;
	for (const auto* plugin : { "Skyrim.esm", "Update.esm", "Dawnguard.esm", "HearthFires.esm", "Dragonborn.esm", "hearthfires.ESM" })
		CHECK(IsBaseGameWorld(plugin));
	for (const auto* plugin : { "", "BSHeartland.esm", "Skyrim.esp", "Skyrim.esm.esp", "SkyrimVR.esm" })
		CHECK_FALSE(IsBaseGameWorld(plugin));
}

TEST_CASE("Tiles cover the original distant water only with a square for each cell", "[water][cache]")
{
	using WaterCacheBuild::CoversOriginalWater;
	constexpr std::uint32_t fullChunk = 32 * 32;
	CHECK(CoversOriginalWater(fullChunk, fullChunk * 2));
	CHECK_FALSE(CoversOriginalWater(fullChunk - 1, fullChunk * 2));
	CHECK(CoversOriginalWater(3, 4));
	CHECK_FALSE(CoversOriginalWater(3, 7));
	CHECK(CoversOriginalWater(0, 0));
}

TEST_CASE("Worldspace workers serialize native reads across plugins", "[water][cache]")
{
	std::atomic_flag busy{};
	std::atomic_bool overlap{};
	struct Source
	{
		std::atomic_flag& busy;
		std::atomic_bool& overlap;
		Source* threadSafeParent{};
		const char* fileName{};
		RE::NiFile* file = &openStream;
		unsigned calls{};

		void Begin()
		{
			if (busy.test_and_set())
				overlap = true;
			std::this_thread::yield();
		}

		Source* Duplicate()
		{
			Begin();
			++calls;
			busy.clear();
			thread_local Source reader{ busy, overlap, this };
			return &reader;
		}

		bool OpenTES(RE::NiFile::OpenMode, bool) { return true; }
		void CloseTES(bool)
		{
			Begin();
			busy.clear();
		}
		bool SeekCell(int*, int, int)
		{
			Begin();
			return true;
		}
		bool SeekLandscapeForCurrentCell() { return true; }
	};
	Source first{ busy, overlap }, second{ busy, overlap };
	std::barrier start(2);
	std::atomic_bool valid{ true };
	const auto read = [&](Source* source) {
		int world{};
		const std::array sources{ source };
		WaterCacheBuild::FileReaders files(&sources);
		const auto readWater = [&](Source* reader) {
			if (reader == source)
				valid = false;
		};
		for (int x = 0; x < 100; ++x) {
			start.arrive_and_wait();
			if (!files.ReadCell(&world, x, 0, readWater, [&](Source*) { busy.clear(); }))
				valid = false;
		}
	};
	std::jthread worker(read, &first);
	read(&second);
	worker.join();
	CHECK(valid.load());
	CHECK_FALSE(overlap.load());
	CHECK(first.calls == 1);
	CHECK(second.calls == 1);
}

TEST_CASE("Water overrides and landscapes follow reverse load order", "[water][cache]")
{
	struct Source
	{
		bool cell, land;
		int opens{}, seeks{};
		Source* threadSafeParent{};
		const char* fileName{};
		RE::NiFile* file = &openStream;

		Source* Duplicate()
		{
			++opens;
			return this;
		}
		bool OpenTES(RE::NiFile::OpenMode, bool) { return true; }
		void CloseTES(bool) {}
		bool SeekCell(int*, int, int)
		{
			++seeks;
			return cell;
		}
		bool SeekLandscapeForCurrentCell() { return land; }
	};
	Source unused{ true, true }, base{ true, true }, patch{ true, false }, missing{ false, false };
	const std::array sources{ &unused, &base, &patch, &missing };
	WaterCacheBuild::FileReaders files(&sources);
	int world{};
	Source* water{};
	Source* land{};
	const auto read = [&] {
		return files.ReadCell(&world, 0, 0, [&](Source* file) { water = file; }, [&](Source* file) { land = file; });
	};
	SECTION("An override inherits the original landscape")
	{
		CHECK(read());
		CHECK(water == &patch);
		CHECK(land == &base);
		CHECK(base.seeks == 1);
		CHECK(unused.opens == 0);
	}
	SECTION("An override includes its own landscape")
	{
		patch.land = true;
		CHECK(read());
		CHECK(water == &patch);
		CHECK(land == &patch);
		CHECK(base.opens == 0);
	}
	SECTION("No landscape is available")
	{
		base.land = unused.land = false;
		CHECK_FALSE(read());
		CHECK(water == &patch);
		CHECK_FALSE(land);
	}
	CHECK(patch.seeks == 1);
	CHECK(missing.seeks == 1);
}

TEST_CASE("Plugin copies stay open for one worldspace only", "[water][cache]")
{
	struct Source
	{
		Source* threadSafeParent{};
		Source* copy{};
		const char* fileName = "Test.esp";
		bool readable = true;
		RE::NiFile* file = &openStream;

		Source* Duplicate() { return copy ? copy : this; }
		bool OpenTES(RE::NiFile::OpenMode, bool)
		{
			if (file)
				return true;
			file = readable ? &openStream : &failedStream;
			return readable;
		}
		void CloseTES(bool force) { file = force ? nullptr : file; }
		bool SeekCell(int*, int, int) { return true; }
		bool SeekLandscapeForCurrentCell() { return true; }
	};
	Source engineFile, copy{ &engineFile };
	engineFile.copy = &copy;
	const std::array sources{ &engineFile };
	const auto build = [&] {
		WaterCacheBuild::FileReaders files(&sources);
		int world{};
		const auto checkOpen = [](Source* source) { CHECK(source->file == &openStream); };
		const bool found = files.ReadCell(&world, 0, 0, checkOpen, checkOpen);
		CHECK(found);
	};
	SECTION("The next worldspace reopens the closed copy")
	{
		build();
		CHECK_FALSE(copy.file);
		build();
		CHECK_FALSE(copy.file);
	}
	SECTION("A copy that cannot be opened stops the build")
	{
		copy.file = GENERATE(static_cast<RE::NiFile*>(nullptr), &failedStream);
		copy.readable = false;
		CHECK_THROWS(build());
		CHECK_FALSE(copy.file);
	}
	SECTION("The engine's own file stays open")
	{
		engineFile.copy = nullptr;
		build();
	}
	CHECK(engineFile.file == &openStream);
}
