#include "Utils/CompileThreadLimit.h"

#include <catch2/catch_test_macros.hpp>

using Util::GetCompileThreadLimit;

TEST_CASE("Shader compiles leave processors free during start-up", "[compile-thread-limit]")
{
	CHECK(GetCompileThreadLimit(30, 32, true) == 16);
	CHECK(GetCompileThreadLimit(7, 8, true) == 4);
}

TEST_CASE("The selected compile thread count applies after start-up", "[compile-thread-limit]")
{
	CHECK(GetCompileThreadLimit(30, 32, false) == 30);
	CHECK(GetCompileThreadLimit(1, 32, false) == 1);
}

TEST_CASE("Start-up never raises the selected compile thread count", "[compile-thread-limit]")
{
	CHECK(GetCompileThreadLimit(4, 32, true) == 4);
}

TEST_CASE("At least one shader compile can always run", "[compile-thread-limit]")
{
	CHECK(GetCompileThreadLimit(1, 1, true) == 1);
	CHECK(GetCompileThreadLimit(0, 0, true) == 1);
	CHECK(GetCompileThreadLimit(0, 32, false) == 1);
}
