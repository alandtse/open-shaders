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
