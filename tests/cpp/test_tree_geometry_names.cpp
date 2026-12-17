#include "Features/Wind/TreeGeometryNames.h"

#include <catch2/catch_test_macros.hpp>

TEST_CASE("Trunk names match in any case", "[wind-tree]")
{
	for (std::string_view name : { "trunk", "Trunk", "TRUNK", "tRuNk" })
		REQUIRE(TreeGeometryNames::IsTrunk(name));
}

TEST_CASE("Overlay trunk names match by prefix in any case", "[wind-tree]")
{
	for (std::string_view name : { "OS_TRUNK", "OS_TRUNK_01", "os_trunk", "Os_Trunk_Lower" })
		REQUIRE(TreeGeometryNames::IsTrunk(name));
}

TEST_CASE("Other names are not trunks", "[wind-tree]")
{
	for (std::string_view name : { "", "trunks", "trunk01", "fallen trunk", "OS_TRUN", "OS_TREE", "leaves" })
		REQUIRE_FALSE(TreeGeometryNames::IsTrunk(name));
}

TEST_CASE("Leaves names match in any case and only exactly", "[wind-tree]")
{
	for (std::string_view name : { "leaves", "Leaves", "LEAVES" })
		REQUIRE(TreeGeometryNames::IsLeaves(name));
	for (std::string_view name : { "", "leaf", "leaves2", "oak leaves", "trunk" })
		REQUIRE_FALSE(TreeGeometryNames::IsLeaves(name));
}
