#include <Windows.h>

#include "Utils/ShaderCompileEstimate.h"
#include "Utils/ShaderCostEstimate.h"

#include <catch2/catch_test_macros.hpp>

using Util::ShaderCostEstimate::InlinedSize;
using Util::ShaderCostEstimate::kBytesPerPriorityPoint;
using Util::ShaderCostEstimate::Priority;

TEST_CASE("Shader loading starts a fresh clock after each idle period", "[shadercostestimate]")
{
	Util::ShaderBatchProgress batch;
	batch.Enqueue(1000, false, false);
	batch.Enqueue(2000, true, false);
	CHECK_FALSE(batch.compiling);
	CHECK(batch.ElapsedMs(4000, 1000) == 3000.0);

	batch.MarkCompile(false);
	batch.Enqueue(5000, true, false);
	CHECK(batch.compiling);
	CHECK_FALSE(batch.standaloneCompiling);
	CHECK(batch.ElapsedMs(6000, 1000) == 5000.0);

	batch.Enqueue(10000, false, false);
	CHECK_FALSE(batch.compiling);
	CHECK(batch.ElapsedMs(12000, 1000) == 2000.0);
	batch.Enqueue(15000, false, false);
	CHECK(batch.ElapsedMs(18000, 1000) == 3000.0);
}

TEST_CASE("Feature shader batches keep their own compile label", "[shadercostestimate]")
{
	Util::ShaderBatchProgress batch;
	batch.Enqueue(1000, false, false);
	CHECK_FALSE(batch.standaloneCompiling);
	batch.MarkCompile(true);
	batch.Enqueue(2000, false, true);
	CHECK(batch.compiling);
	CHECK(batch.standaloneCompiling);
	batch.MarkCompile(false);
	batch.Enqueue(3000, true, true);
	CHECK(batch.standaloneCompiling);

	batch.Enqueue(4000, true, false);
	CHECK(batch.compiling);
	CHECK_FALSE(batch.standaloneCompiling);
	CHECK(batch.ElapsedMs(5000, 1000) == 4000.0);
	batch.Enqueue(6000, false, false);
	CHECK_FALSE(batch.compiling);
	CHECK_FALSE(batch.standaloneCompiling);
}

TEST_CASE("Inlined size counts every call site", "[shadercostestimate]")
{
	// Bodies without whitespace: "{return1;}" is 10 bytes, "{a();a();}" is 10.
	const auto source = "float a() { return 1; }\nvoid main() { a(); a(); }\n";
	CHECK(InlinedSize(source, "a") == 10);
	CHECK(InlinedSize(source, "main") == 30);
}

TEST_CASE("Inlined size reads attributes, semantics, namespaces and directives", "[shadercostestimate]")
{
	const auto source =
		"#line 1 \"x.hlsl\"\r\n"
		"cbuffer C : register(b0) { float4 v; };\r\n"
		"namespace N { float a() { return 1; } }\r\n"
		"[ numthreads ( 8 , 8 , 1 ) ] void main ( uint3 id : SV_DispatchThreadID ) { N :: a ( ) ; }\r\n"
		"float4 ps ( float2 uv : TEXCOORD0 ) : SV_Target { return 0 ; }\r\n";
	CHECK(InlinedSize(source, "main") == 19);
	CHECK(InlinedSize(source, "ps") == 10);
}

TEST_CASE("Inlined size ignores code the entry point cannot reach", "[shadercostestimate]")
{
	const auto source = "void heavy() { x = 1234567890; }\nvoid main() { }\n";
	CHECK(InlinedSize(source, "main") == 2);
	CHECK(InlinedSize(source, "missing") == 0);
}

TEST_CASE("Inlined size terminates on name collision cycles", "[shadercostestimate]")
{
	const auto source = "void a() { b(); }\nvoid b() { a(); }\n";
	CHECK(InlinedSize(source, "a") == 12);
}

TEST_CASE("Priority scales with inlined size", "[shadercostestimate]")
{
	const std::string source = "void main() { x = " + std::string(kBytesPerPriorityPoint * 10, '1') + "; }";
	CHECK(Priority(source, "main") == 10);
}

TEST_CASE("Heavy first compiles calibrate the remaining shader mix", "[shadercostestimate]")
{
	Util::ShaderCompileEstimate estimate;
	for (size_t i = 0; i < 3; ++i)
		estimate.matrix[i] = { 60000.0 };
	for (size_t i = 3; i < 103; ++i)
		estimate.matrix[i] = { 100.0 };
	estimate.Compiled(0, 120000.0);
	estimate.Compiled(1, 600000.0);
	CHECK(estimate.RemainingMs(1000, 1000, 10) == 0.0);
	estimate.Compiled(2, 120000.0);
	CHECK(estimate.RemainingMs(1000, 1000, 10) == 2000.0);
	CHECK(estimate.RemainingMs(1000, 1000, 2) == 10000.0);
	estimate.ResetCalibration();
	CHECK(estimate.RemainingMs(1000, 1000, 2) == 0.0);
}

TEST_CASE("Reused and failed jobs cannot calibrate the estimate", "[shadercostestimate]")
{
	Util::ShaderCompileEstimate estimate;
	for (size_t i = 0; i < 10; ++i)
		estimate.matrix[i] = { 2000.0 };
	for (size_t i = 0; i < 3; ++i)
		estimate.Complete(i, 0, true);
	estimate.Complete(3, 0, false);
	estimate.matrix[10] = { 0.0 };
	estimate.Compiled(10, 2000.0);
	CHECK(estimate.RemainingMs(1000, 1000, 1) == 0.0);
	for (size_t i = 4; i < 7; ++i)
		estimate.Compiled(i, 2000.0);
	CHECK(estimate.RemainingMs(1000, 1000, 1) == 3000.0);
	estimate.standalone[1] = { 12000.0, 1000 };
	CHECK(estimate.RemainingMs(3000, 1000, 8) == 10000.0);
	estimate.matrix[11] = { std::nullopt };
	CHECK(estimate.RemainingMs(4000, 1000, 8) == 0.0);
}

TEST_CASE("A completion after a scoped eviction keeps the replacement estimate", "[shadercostestimate]")
{
	Util::ShaderCompileEstimate estimate;
	estimate.matrix[7] = { 2000.0, 0, 101 };
	estimate.Complete(7, 100, true);
	CHECK(estimate.matrix.contains(7));
	estimate.Complete(7, 101, true);
	CHECK(estimate.matrix.empty());
}
