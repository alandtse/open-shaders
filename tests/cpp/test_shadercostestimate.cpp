#include "Utils/ShaderCostEstimate.h"

#include <catch2/catch_test_macros.hpp>

using Util::ShaderCostEstimate::InlinedSize;
using Util::ShaderCostEstimate::kBytesPerPriorityPoint;
using Util::ShaderCostEstimate::Priority;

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
