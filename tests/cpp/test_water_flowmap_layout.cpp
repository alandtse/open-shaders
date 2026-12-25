#include "Features/UnifiedWater/FlowmapCacheSelection.h"
#include "Features/UnifiedWater/FlowmapLayout.h"
#include <catch2/catch_test_macros.hpp>
#include <limits>

TEST_CASE("Only bounded generated atlas filenames are eligible for loading or cleanup", "[water][flowmap]")
{
	using WaterFlowmapLayout::ParseFilename;
	const auto layout = ParseFilename("Tamriel-Flowmap.64.53.21.-4.0123456789ABCDEF.dds", 256);
	REQUIRE(layout);
	CHECK(layout->width == 64);
	CHECK(layout->height == 53);
	CHECK(layout->offsetX == 21);
	CHECK(layout->offsetY == -4);
	CHECK(ParseFilename("Tamriel-Flowmap.64.53.21.-4.dds", 256));
	CHECK(ParseFilename("tamriel-flowmap.64.53.21.-4.0123456789abcdef.DDS", 256));
	CHECK_FALSE(ParseFilename("Tamriel-Flowmaq.64.53.21.-4.dds", 256));
	CHECK_FALSE(ParseFilename("Tamriel-Flowmap.dds", 256));
	CHECK_FALSE(ParseFilename("Tamriel-Flowmap..dds", 256));
	CHECK_FALSE(ParseFilename("Tamriel-Flowmap.64.53.21.-4.backup.dds", 256));
	CHECK_FALSE(ParseFilename("Tamriel-Flowmap.64.53.21.-4.0123456789ABCDEG.dds", 256));
	CHECK_FALSE(ParseFilename("Tamriel-Flowmap.64.53.21.dds", 256));
	CHECK_FALSE(ParseFilename("Tamriel-Flowmap.64.53.21.-257.dds", 256));
	CHECK_FALSE(ParseFilename("Tamriel-Flowmap.0.53.21.5.dds", 256));
	CHECK_FALSE(ParseFilename("Tamriel-Flowmap.64.53.99999999999.5.dds", 256));
	CHECK_FALSE(ParseFilename("../Tamriel-Flowmap.64.53.21.-4.dds", 256));
}

TEST_CASE("Water flowmap cell dimensions are bounded", "[water][flowmap]")
{
	using namespace WaterFlowmapLayout;
	REQUIRE(ValidCells(1, 1));
	REQUIRE(ValidCells(MaxCells, MaxCells));
	REQUIRE_FALSE(ValidCells(0, 1));
	REQUIRE_FALSE(ValidCells(1, -1));
	REQUIRE_FALSE(ValidCells(MaxCells + 1, 1));
	REQUIRE_FALSE(ValidCells(std::numeric_limits<std::int32_t>::max(), 1));
}

TEST_CASE("Water flowmap accepts matching mip reductions only", "[water][flowmap]")
{
	using namespace WaterFlowmapLayout;
	for (std::uint32_t mip = 0; mip < 6; ++mip)
		REQUIRE(MatchesTexture(256u >> mip, 128u >> mip, 4, 2));
	REQUIRE_FALSE(MatchesTexture(128, 128, 4, 2));
	REQUIRE_FALSE(MatchesTexture(4, 2, 4, 2));
	REQUIRE_FALSE(MatchesTexture(0, 0, 0, 0));
	REQUIRE_FALSE(MatchesTexture(64, 64, -1, 1));
}

TEST_CASE("Water flowmap validates source layout before decoding", "[water][flowmap]")
{
	using namespace WaterFlowmapLayout;
	REQUIRE(ValidSourceLayout(64, 64, 1, 1, 6, true));
	REQUIRE(ValidSourceLayout(64, 64, 1, 1, 7, true));
	REQUIRE(ValidSourceLayout(64, 64, 1, 1, 1, false));
	REQUIRE_FALSE(ValidSourceLayout(64, 64, 1, 1, 1, true));
	REQUIRE_FALSE(ValidSourceLayout(64, 64, 1, 1, 0, false));
	REQUIRE_FALSE(ValidSourceLayout(64, 64, 1, 1, 8, true));
	REQUIRE_FALSE(ValidSourceLayout(64, 64, 1, 2, 6, true));
	REQUIRE_FALSE(ValidSourceLayout(64, 64, 2, 1, 6, true));
	REQUIRE_FALSE(ValidSourceLayout(128, 64, 1, 1, 6, true));
	REQUIRE_FALSE(ValidSourceLayout(64, 32, 1, 1, 6, true));
	REQUIRE_FALSE(ValidSourceLayout(std::numeric_limits<std::uint64_t>::max(), 64, 1, 1, 6, true));
}

TEST_CASE("Water flowmap selection preserves the validated generation", "[water][flowmap]")
{
	using namespace WaterFlowmapCacheSelection;
	const std::string filename = "Tamriel-Flowmap.128.64.-64.-32.123ABC.dds";
	const auto identity = std::numeric_limits<std::uint64_t>::max();
	const auto document = nlohmann::json::parse(Create(identity, filename).dump());
	REQUIRE(Read(document, identity) == filename);
	REQUIRE_FALSE(Read(document, identity - 1));
	REQUIRE(Read(Create(0, "Tamriel-Flowmap.1.1.0.0.dds"), 0));
}

TEST_CASE("Water flowmap selection rejects malformed metadata", "[water][flowmap]")
{
	using namespace WaterFlowmapCacheSelection;
	const auto valid = Create(42, "Tamriel-Flowmap.1.1.0.0.A.dds");
	for (const auto& field : { "schema", "identity", "filename" }) {
		auto document = valid;
		document.erase(field);
		REQUIRE_FALSE(Read(document, 42));
		document = valid;
		document[field] = nullptr;
		REQUIRE_FALSE(Read(document, 42));
	}
	for (const nlohmann::json& bad : { nlohmann::json(-1), nlohmann::json(42.0), nlohmann::json("42"), nlohmann::json(true) }) {
		auto document = valid;
		document["identity"] = bad;
		REQUIRE_FALSE(Read(document, 42));
	}
	auto document = valid;
	document["schema"] = SchemaVersion + 1;
	REQUIRE_FALSE(Read(document, 42));
	REQUIRE_FALSE(Read(nlohmann::json::array(), 42));
}

TEST_CASE("Water flowmap selection confines filenames to the cache directory", "[water][flowmap]")
{
	using namespace WaterFlowmapCacheSelection;
	for (const std::string name : { "", ".", "..", "../map.dds", R"(..\map.dds)", R"(C:\map.dds)",
			 R"(\\server\map.dds)", "/map.dds", "map.dds:stream", "map.dds ", "map?.dds" })
		REQUIRE_FALSE(Read(Create(42, name), 42));
	REQUIRE_FALSE(Read(Create(42, std::string("map.dds\0ignored", 15)), 42));
	REQUIRE_FALSE(Read(Create(42, std::string(129, 'a')), 42));
}
