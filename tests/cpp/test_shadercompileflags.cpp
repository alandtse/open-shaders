// Unit tests for Util::ShaderCompileFlags, the single flag policy shared by the runtime compile
// paths, the precompiled-cache builder and the shader tests.

#include "Utils/ShaderCompileFlags.h"

#include <catch2/catch_test_macros.hpp>
#include <string>

using namespace Util::ShaderCompileFlags;

TEST_CASE("SkipsOptimization: Lighting and Effect pixel shaders on the default flag policy", "[shadercompileflags]")
{
	CHECK(SkipsOptimization(true, false, false, false));
	CHECK(SkipsOptimization(false, true, false, false));
	CHECK_FALSE(SkipsOptimization(false, false, false, false));
}

TEST_CASE("SkipsOptimization: partial precision and avoid flow control keep their own policy", "[shadercompileflags]")
{
	CHECK_FALSE(SkipsOptimization(true, false, true, false));
	CHECK_FALSE(SkipsOptimization(true, false, false, true));
	CHECK_FALSE(SkipsOptimization(false, true, true, false));
	CHECK_FALSE(SkipsOptimization(false, true, false, true));
	CHECK_FALSE(SkipsOptimization(true, true, true, true));
}

TEST_CASE("Resolve: release Effect pixel shader skips optimization instead of /O3", "[shadercompileflags]")
{
	const auto flags = Resolve(false, true, false, false, false, false);
	CHECK((flags & Flags::kSkipOptimization) != 0u);
	CHECK((flags & Flags::kOptimizationLevel3) == 0u);
	CHECK((flags & Flags::kEnableStrictness) != 0u);
	CHECK((flags & Flags::kDebug) == 0u);
}

TEST_CASE("Resolve: release Lighting pixel shader skips optimization", "[shadercompileflags]")
{
	const auto flags = Resolve(true, false, false, false, false, false);
	CHECK((flags & Flags::kSkipOptimization) != 0u);
	CHECK((flags & Flags::kOptimizationLevel3) == 0u);
}

TEST_CASE("Resolve: other shaders keep /O3", "[shadercompileflags]")
{
	for (const auto flags : { Resolve(false, false, false, false, false, false), Resolve(false, false, false, false, false, true) }) {
		CHECK((flags & Flags::kOptimizationLevel3) != 0u);
		CHECK((flags & Flags::kSkipOptimization) == 0u);
	}
}

TEST_CASE("Resolve: Developer Mode still skips optimization and keeps debug info", "[shadercompileflags]")
{
	const auto flags = Resolve(false, true, true, false, false, false);
	CHECK((flags & Flags::kDebug) != 0u);
	CHECK((flags & Flags::kSkipOptimization) != 0u);
	CHECK((flags & Flags::kEnableStrictness) == 0u);
	CHECK((flags & Flags::kOptimizationLevel3) == 0u);
}

TEST_CASE("Resolve: partial precision and avoid flow control disable the skip", "[shadercompileflags]")
{
	CHECK(Resolve(false, true, false, true, false, false) == (Flags::kEnableStrictness | Flags::kOptimizationLevel3 | Flags::kPartialPrecision));
	CHECK(Resolve(false, true, false, false, true, false) == (Flags::kEnableStrictness | Flags::kOptimizationLevel3 | Flags::kAvoidFlowControl));
}

TEST_CASE("Resolve: disk cache adds skip-validation without changing the optimization choice", "[shadercompileflags]")
{
	const auto cached = Resolve(false, true, false, false, false, true);
	const auto uncached = Resolve(false, true, false, false, false, false);
	CHECK(cached == (uncached | Flags::kSkipValidation));
	CHECK((Resolve(false, false, false, false, false, true) & Flags::kSkipValidation) != 0u);
}

TEST_CASE("DigestTag: matches the builder so the shipped cache stays usable", "[shadercompileflags]")
{
	// The builder re-derives the same digests in tools/build-shader-cache.py; these strings are
	// what its global_digests table hashes, so a change here silently invalidates every blob.
	CHECK(std::string(DigestTag(true)) == "opt=skip;");
	CHECK(std::string(DigestTag(false)).empty());
}

TEST_CASE("DigestTag: the optimized case adds nothing so shipped caches stay valid", "[shadercompileflags]")
{
	CHECK(std::string(DigestTag(true)) == "opt=skip;");
	// An empty tag keeps the digest of every non-skipping permutation identical to the shipped
	// cache built before this policy existed; a non-empty tag would miss it on the next boot.
	CHECK(std::string(DigestTag(false)).empty());
}
