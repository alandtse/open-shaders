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

TEST_CASE("Worldspace workers share source access but keep their own readers", "[water][cache]")
{
	struct Source
	{
		std::atomic_uint calls{};
		std::atomic_flag busy{};
		std::atomic_bool overlap{};

		Source* Duplicate()
		{
			if (busy.test_and_set())
				overlap = true;
			++calls;
			std::this_thread::yield();
			busy.clear();
			static thread_local Source reader;
			return &reader;
		}
	};
	Source unused, shared;
	const std::array sources{ &unused, &shared };
	std::barrier start(2);
	std::atomic_bool valid{ true };
	const auto read = [&] {
		WaterCacheBuild::FileReaders files(&sources);
		start.arrive_and_wait();
		auto* reader = files[1];
		if (!reader || reader == &shared || files[1] != reader)
			valid = false;
	};
	std::jthread worker(read);
	read();
	worker.join();
	CHECK(valid.load());
	CHECK_FALSE(shared.overlap.load());
	CHECK(shared.calls.load() == 2);
	CHECK(unused.calls.load() == 0);
}
