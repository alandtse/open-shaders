// Unit tests for explicit "no texture" entries in Advanced Skin materials
// (src/Features/Skin/Material/Material.h).

#include "skin_material_prelude.h"

#include "Features/Skin/Material/Material.h"

#include <catch2/catch_test_macros.hpp>

#include <string>

using namespace SkinMaterials;

namespace
{
	Definition Read(const std::string& a_text)
	{
		return Parse({ reinterpret_cast<const uint8_t*>(a_text.data()), a_text.size() });
	}

	Changes TurnOff(size_t a_slot)
	{
		Changes changes;
		changes.textures[a_slot] = { TextureMode::Default, {} };
		return changes;
	}
}

TEST_CASE("Skin material keeps an explicit none through a file round trip", "[skin]")
{
	const auto material = Apply({}, TurnOff(0));
	const auto text = Encode(material, std::nullopt).dump();
	const auto read = Read(text);
	REQUIRE(read.status == Status::Valid);
	CHECK(read.material.none[0]);
	CHECK_FALSE(read.material.none[1]);
	CHECK(read.material.textures[0].empty());
}

TEST_CASE("Skin character changes encode explicit none as an empty string", "[skin]")
{
	const auto encoded = Encode(TurnOff(1));
	CHECK(encoded.at("textures").at("wet") == "");
	CHECK_FALSE(encoded.at("textures").contains("controls"));
	CHECK(DecodeChanges(json::parse(encoded.dump())) == TurnOff(1));
}

TEST_CASE("Skin material with only an explicit none is not empty", "[skin]")
{
	CHECK(Material{}.Empty());
	CHECK_FALSE(Apply({}, TurnOff(0)).Empty());
}

TEST_CASE("A disabled skin material drops its explicit none", "[skin]")
{
	auto material = Apply({}, TurnOff(0));
	material.enabled = false;
	CHECK_FALSE(Resolve(material, {}).none[0]);
}

TEST_CASE("A named skin texture replaces an earlier explicit none", "[skin]")
{
	Changes named;
	named.textures[0] = { TextureMode::Resource, "textures/a/head_rfaos.dds" };
	const auto material = Apply(Apply({}, TurnOff(0)), named);
	CHECK_FALSE(material.none[0]);
	CHECK(material.textures[0] == "textures/a/head_rfaos.dds");
}
