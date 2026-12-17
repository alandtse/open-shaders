#include "Utils/ShaderLookupCache.h"

#include <catch2/catch_test_macros.hpp>

TEST_CASE("Stored pointer is found while the epoch matches", "[shader-lookup-cache]")
{
	Util::ShaderLookupCache<int> cache;
	int shader = 0;
	cache.Store(3, 0x1234, 7, &shader);
	REQUIRE(cache.Find(3, 0x1234, 7) == &shader);
}

TEST_CASE("A bumped epoch invalidates every entry", "[shader-lookup-cache]")
{
	Util::ShaderLookupCache<int> cache;
	int shader = 0;
	cache.Store(3, 0x1234, 7, &shader);
	REQUIRE(cache.Find(3, 0x1234, 8) == nullptr);
}

TEST_CASE("Type and descriptor both form the key", "[shader-lookup-cache]")
{
	Util::ShaderLookupCache<int, 1> cache;
	int shader = 0;
	cache.Store(3, 0x1234, 1, &shader);
	REQUIRE(cache.Find(3, 0x1234, 1) == &shader);
	REQUIRE(cache.Find(4, 0x1234, 1) == nullptr);
	REQUIRE(cache.Find(3, 0x1235, 1) == nullptr);
}

TEST_CASE("A colliding store replaces the slot instead of returning the wrong pointer", "[shader-lookup-cache]")
{
	Util::ShaderLookupCache<int, 2> cache;
	int shaders[8] = {};
	for (uint32_t descriptor = 0; descriptor < 8; ++descriptor)
		cache.Store(1, descriptor, 1, &shaders[descriptor]);
	for (uint32_t descriptor = 0; descriptor < 8; ++descriptor) {
		const auto* found = cache.Find(1, descriptor, 1);
		REQUIRE((found == nullptr || found == &shaders[descriptor]));
	}
}

TEST_CASE("An empty cache and a null store never hit", "[shader-lookup-cache]")
{
	Util::ShaderLookupCache<int> cache;
	REQUIRE(cache.Find(0, 0, 0) == nullptr);
	cache.Store(2, 5, 1, nullptr);
	REQUIRE(cache.Find(2, 5, 1) == nullptr);
}
