#include "TruePBR/MaterialExtensions.h"

#include <catch2/catch_test_macros.hpp>

#include <vector>

namespace
{
	using Extensions = PBRMaterialExtensions<int, int>;
}

TEST_CASE("PBR clones keep NIF overrides local without registering for settings updates", "[truepbr]")
{
	std::set<Extensions*> all;
	Extensions source, clone;
	clone.Assign(&clone, all, source);
	CHECK(all.empty());
	source.nifThinSurfaceParameters = std::array{ 0.5f, 0.2f, 0.3f, 1.f };
	source.nifFuzzParameters = std::array{ 0.8f, 1.f };
	clone.Assign(&clone, all, source);
	CHECK(all.empty());
	CHECK(clone.nifThinSurfaceParameters == source.nifThinSurfaceParameters);
	CHECK(clone.nifFuzzParameters == source.nifFuzzParameters);
	clone.nifFuzzParameters.reset();
	CHECK(source.nifFuzzParameters.has_value());
}

TEST_CASE("PBR clones follow the current texture set and projected material across reuse", "[truepbr]")
{
	int textureSet{}, materialObject{};
	std::set<Extensions*> all;
	Extensions source, clone;
	Extensions texture;
	texture.textureSetData = &textureSet;
	source.Assign(&source, all, texture);
	clone.Assign(&clone, all, source);
	clone.Assign(&clone, all, clone);
	REQUIRE(all.size() == 2);
	CHECK(clone.textureSetData == &textureSet);

	Extensions projected;
	projected.materialObjectData = &materialObject;
	projected.lastOwnerRefFormID = 42;
	clone.Assign(&clone, all, projected);
	CHECK(all.contains(&clone));
	CHECK(clone.textureSetData == nullptr);
	CHECK(clone.materialObjectData == &materialObject);
	CHECK(clone.lastOwnerRefFormID == 42);
	CHECK(source.materialObjectData == nullptr);

	clone.Assign(&clone, all, {});
	CHECK_FALSE(all.contains(&clone));
	CHECK(all.contains(&source));
	CHECK(clone.materialObjectData == nullptr);
	CHECK(clone.lastOwnerRefFormID == 0);
}

TEST_CASE("PBR clones retain both settings when the original and other clones are released", "[truepbr]")
{
	int textureSet{}, materialObject{};
	std::set<Extensions*> all;
	Extensions source;
	source.Assign(&source, all, { &textureSet, &materialObject });
	std::vector<Extensions> clones(4096);
	for (auto& clone : clones) {
		clone.Assign(&clone, all, source);
	}
	source.Assign(&source, all, {});
	REQUIRE(all.size() == clones.size());
	for (auto& clone : clones) {
		if (&clone != &clones.front()) {
			clone.Assign(&clone, all, {});
		}
	}
	REQUIRE(all.size() == 1);
	CHECK(all.contains(&clones.front()));
	CHECK(clones.front().textureSetData == &textureSet);
	CHECK(clones.front().materialObjectData == &materialObject);
}
