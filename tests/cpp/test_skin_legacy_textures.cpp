// Unit tests for the Advanced Skin companion texture names
// (src/Features/Skin/Runtime/LegacyTextures.h).

#include "Features/Skin/Runtime/LegacyTextures.h"

#include <catch2/catch_test_macros.hpp>

using SkinLegacy::DerivePaths;

TEST_CASE("Skin companion textures prefer the specular path", "[skin]")
{
	const auto paths = DerivePaths("textures/a/head_s.dds", "textures/b/head_msn.dds");
	CHECK(paths[0] == "textures/a/head_rfaos.dds");
	CHECK(paths[1] == "textures/a/head_wet.dds");
}

TEST_CASE("Skin companion textures fall back to the normal path", "[skin]")
{
	CHECK(DerivePaths("", "textures/a/body_n.dds")[0] == "textures/a/body_rfaos.dds");
	CHECK(DerivePaths("", "textures/a/body_1_msn.dds")[0] == "textures/a/body_1_rfaos.dds");
	CHECK(DerivePaths("textures/a/body_spec.dds", "textures/a/body.dds")[1] == "textures/a/body_wet.dds");
}

TEST_CASE("Skin companion textures need a named map", "[skin]")
{
	CHECK(DerivePaths("", "")[0].empty());
	CHECK(DerivePaths("textures/a/body_spec.dds", "")[1].empty());
}
