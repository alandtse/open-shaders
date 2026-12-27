#include "CSEditor/LightPlacerText.h"

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

using json = nlohmann::ordered_json;

namespace
{
	std::string Write(const json& a_config) { return LightPlacerText::Compact(a_config.dump(1, '\t')); }
}

TEST_CASE("Light Placer filter lists keep plugin names with brackets", "[lightplacer]")
{
	const json config = json::parse(R"([{"lights":[{"whiteList":["0x800~[NIR] Lanterns.esp","0x12~Skyrim.esm"],"blackList":["0x1~A \"B\" [C].esp"]}]}])");
	const auto text = Write(config);
	CHECK(json::parse(text) == config);
	CHECK(text.find(R"("whiteList": ["0x800~[NIR] Lanterns.esp", "0x12~Skyrim.esm"])") != std::string::npos);
}

TEST_CASE("Light Placer text keeps decimals inside strings", "[lightplacer]")
{
	const json config = json::parse(R"([{"models":["lamps\\Embers 1.50\\lamp 2.123456.nif"]}])");
	CHECK(json::parse(Write(config)) == config);
}

TEST_CASE("Light Placer numbers are rounded to four places", "[lightplacer]")
{
	CHECK(json::parse(Write(json{ { "fade", 1.23456789 } })) == json{ { "fade", 1.2346 } });
	CHECK(json::parse(Write(json{ { "fade", -2.5 } })) == json{ { "fade", -2.5 } });
	CHECK(json::parse(Write(json{ { "fade", 1.5e-05 } })) == json{ { "fade", 1.5e-05 } });
	CHECK(Write(json{ { "fade", 2.0 } }).find(": 2\n") != std::string::npos);
}

TEST_CASE("Light Placer text keeps empty filter lists and trailing members", "[lightplacer]")
{
	const json config = json::parse(R"({"whiteList":[],"points":[[1,2,3],[4,5,6]],"data":{"light":"A"}})");
	CHECK(json::parse(Write(config)) == config);
}
