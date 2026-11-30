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

TEST_CASE("Cloud cubemap history goes stale when the trace starts or gains voxels", "[physicalsky]")
{
	using PhysicalSkyShaders::CloudCubemapHistoryStale;
	int voxel = 0, volcanic = 0, full = 0;
	int* const missing = nullptr;

	CHECK(CloudCubemapHistoryStale(missing, &full, &voxel));
	CHECK(CloudCubemapHistoryStale(&full, &voxel, &voxel));
	CHECK_FALSE(CloudCubemapHistoryStale(&voxel, &voxel, &voxel));
	CHECK_FALSE(CloudCubemapHistoryStale(&full, &volcanic, &voxel));
	CHECK_FALSE(CloudCubemapHistoryStale(&voxel, &full, &voxel));
	CHECK_FALSE(CloudCubemapHistoryStale(&full, missing, &voxel));
	CHECK_FALSE(CloudCubemapHistoryStale(&full, &full, missing));
}
