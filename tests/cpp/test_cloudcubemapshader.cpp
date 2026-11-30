#include "Features/PhysicalSky/CloudCubemapShader.h"

#include <catch2/catch_test_macros.hpp>

using PhysicalSkyShaders::SelectCloudCubemapShader;

TEST_CASE("Cloud cubemap shader follows the active cloud content", "[physicalsky]")
{
	int voxel = 0, volcanic = 0, full = 0;

	CHECK(SelectCloudCubemapShader(true, false, &voxel, &volcanic, &full) == &voxel);
	CHECK(SelectCloudCubemapShader(true, true, &voxel, &volcanic, &full) == &voxel);
	CHECK(SelectCloudCubemapShader(false, true, &voxel, &volcanic, &full) == &volcanic);
	CHECK(SelectCloudCubemapShader(false, false, &voxel, &volcanic, &full) == &full);
}

TEST_CASE("Cloud cubemap shader falls back while a variant compiles", "[physicalsky]")
{
	int volcanic = 0, full = 0;
	int* const missing = nullptr;

	CHECK(SelectCloudCubemapShader(true, false, missing, &volcanic, &full) == &full);
	CHECK(SelectCloudCubemapShader(true, true, missing, &volcanic, &full) == &volcanic);
	CHECK(SelectCloudCubemapShader(false, true, missing, missing, &full) == &full);
	CHECK(SelectCloudCubemapShader(false, true, missing, &volcanic, missing) == &volcanic);
}

TEST_CASE("Cloud cubemap shader is absent until one that fits has compiled", "[physicalsky]")
{
	int voxel = 0, volcanic = 0;
	int* const missing = nullptr;

	CHECK(SelectCloudCubemapShader(false, false, &voxel, &volcanic, missing) == nullptr);
	CHECK(SelectCloudCubemapShader(true, false, missing, &volcanic, missing) == nullptr);
}
