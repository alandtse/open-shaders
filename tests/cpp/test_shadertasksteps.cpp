#include "Utils/ShaderTaskSteps.h"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <thread>

using namespace Util::ShaderTaskSteps;
using namespace std::chrono_literals;

TEST_CASE("Shader task steps time only the work inside them", "[shadertasksteps]")
{
	Recorder recorder;
	const int result = Timed(Step::DriverCreate, [] {
		std::this_thread::sleep_for(20ms);
		return 7;
	});

	CHECK(result == 7);
	CHECK(recorder.GetTimes()[Step::DriverCreate] >= 15.0);
	CHECK(recorder.GetTimes()[Step::Compile] == 0.0);
}

TEST_CASE("A nested shader task step is not counted twice", "[shadertasksteps]")
{
	Recorder recorder;
	const auto start = Util::GetQpcTicks();
	{
		const ScopedStep outer(Step::CacheLoad);
		const ScopedStep inner(Step::SharedWait);
		std::this_thread::sleep_for(20ms);
	}
	const double wallMs = Util::QpcElapsedUs(start, Util::GetQpcTicks(), Util::GetQpcFrequency()) / 1000.0;
	const auto& times = recorder.GetTimes();

	CHECK(times[Step::SharedWait] >= 15.0);
	CHECK(times[Step::CacheLoad] < times[Step::SharedWait]);
	CHECK(times[Step::CacheLoad] + times[Step::SharedWait] <= wallMs);
}

TEST_CASE("Shader task steps need a recorder on the same thread", "[shadertasksteps]")
{
	Recorder recorder;
	std::thread([] { Timed(Step::Compile, [] { std::this_thread::sleep_for(5ms); }); }).join();
	CHECK(recorder.GetTimes()[Step::Compile] == 0.0);

	{
		Recorder inner;
		Timed(Step::Compile, [] { std::this_thread::sleep_for(5ms); });
		CHECK(inner.GetTimes()[Step::Compile] > 0.0);
	}
	CHECK(recorder.GetTimes()[Step::Compile] == 0.0);
}
