#include "Features/UnifiedWater/WaterCacheBuild.h"

#include <BS_thread_pool.hpp>
#include <array>
#include <atomic>
#include <barrier>
#include <catch2/catch_test_macros.hpp>
#include <stdexcept>
#include <string>
#include <thread>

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
			thread_local Source reader{ busy, overlap };
			return &reader;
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

		Source* Duplicate()
		{
			++opens;
			return this;
		}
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
