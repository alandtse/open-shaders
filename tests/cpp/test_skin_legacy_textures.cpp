// Unit tests for the Advanced Skin companion texture names and format decisions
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

TEST_CASE("Skin placeholder textures are small on either side", "[skin]")
{
	using SkinLegacy::IsPlaceholder;
	CHECK(IsPlaceholder(32, 32));
	CHECK(IsPlaceholder(2048, 32));
	CHECK(IsPlaceholder(16, 2048));
	CHECK_FALSE(IsPlaceholder(33, 33));
}

TEST_CASE("Skin materials may name sRGB variants but not old formats", "[skin]")
{
	using SkinLegacy::IsNamedFormat;
	CHECK(IsNamedFormat(DXGI_FORMAT_BC1_UNORM));
	CHECK(IsNamedFormat(DXGI_FORMAT_BC1_UNORM_SRGB));
	CHECK(IsNamedFormat(DXGI_FORMAT_B8G8R8A8_UNORM_SRGB));
	CHECK_FALSE(IsNamedFormat(DXGI_FORMAT_B8G8R8X8_UNORM));
	CHECK_FALSE(IsNamedFormat(DXGI_FORMAT_BC4_UNORM));
	CHECK_FALSE(IsNamedFormat(DXGI_FORMAT_R8_UNORM));
}

TEST_CASE("Skin grayscale wet pixels allow block compression rounding", "[skin]")
{
	using SkinLegacy::IsGrayscalePixel;
	CHECK(IsGrayscalePixel(132, 130, 132, 255));
	CHECK(IsGrayscalePixel(100, 108, 100, 253));
	CHECK_FALSE(IsGrayscalePixel(100, 109, 100, 255));
	CHECK_FALSE(IsGrayscalePixel(128, 128, 128, 252));
	CHECK(IsGrayscalePixel(90, 0, 0, 0));
}
