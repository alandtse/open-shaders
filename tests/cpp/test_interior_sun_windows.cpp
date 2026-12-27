#include "Features/InteriorSun/WindowFiles.h"

#include <catch2/catch_test_macros.hpp>

TEST_CASE("Interior Sun reads the original window list before mod JSON files", "[interior-sun]")
{
	const std::filesystem::path folder = "InteriorSun";
	const auto original = folder / "InteriorSunWindows.json";
	const auto first = folder / "Castle.JSON";
	const auto second = folder / "Temple.json";
	std::vector files{ first, original, folder / "Temple.dds", second, folder / "Temple.json.bak" };

	InteriorSunWindows::SelectWindowFiles(files);
	CHECK(files == std::vector{ original, first, second });
}

TEST_CASE("Interior Sun accepts mod window lists without the original file", "[interior-sun]")
{
	std::vector<std::filesystem::path> files{ "Castle.json", "Temple.json" };
	const auto expected = files;
	InteriorSunWindows::SelectWindowFiles(files);
	CHECK(files == expected);
}
