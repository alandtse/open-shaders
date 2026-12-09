#include "Features/DetailMaps/RuleCache.h"

#include <catch2/catch_test_macros.hpp>

#include <string>

namespace
{
	struct Texture
	{};
	struct Set
	{};

	using Cache = DetailMapsRules::RuleCache<Texture, Set, std::string>;

	struct CountingMatch
	{
		int32_t rule = DetailMapsRules::NoMatch;
		int calls = 0;

		int32_t operator()(const char*)
		{
			++calls;
			return rule;
		}
	};
}

TEST_CASE("An unmatched texture shared by texture sets is matched once", "[detailmaps]")
{
	Cache cache;
	Texture texture;
	Set first, second;
	CountingMatch match;
	const std::string name = "textures\\clutter\\common.dds";

	for (int draw = 0; draw < 8; ++draw) {
		const Set* set = draw % 2 ? &first : &second;
		CHECK(cache.Find(&texture, name, set, "Textures/Clutter/Common.dds", match) == DetailMapsRules::NoMatch);
	}
	CHECK(match.calls == 1);
}

TEST_CASE("A texture set with a different diffuse path is matched per set", "[detailmaps]")
{
	Cache cache;
	Texture texture;
	Set first, second;
	CountingMatch match;
	const std::string name = "textures\\replaced.dds";

	cache.Find(&texture, name, &first, "textures\\original.dds", match);
	cache.Find(&texture, name, &second, "textures\\other.dds", match);
	CHECK(match.calls == 3);
}

TEST_CASE("An unnamed texture alternating between texture sets matches each set once", "[detailmaps]")
{
	Cache cache;
	Texture texture;
	Set first, second;
	CountingMatch match;
	const char* firstPath = "textures\\architecture\\floor.dds";
	const char* secondPath = "textures\\architecture\\beam.dds";

	for (int draw = 0; draw < 8; ++draw) {
		const bool odd = draw % 2;
		cache.Find(&texture, std::string(), odd ? &first : &second, odd ? firstPath : secondPath, match);
	}
	CHECK(match.calls == 3);
}

TEST_CASE("A texture set whose diffuse path changes rematches", "[detailmaps]")
{
	Cache cache;
	Texture texture;
	Set set;
	CountingMatch match;
	const std::string before = "textures\\before.dds";
	const std::string after = "textures\\after.dds";

	cache.Find(&texture, std::string(), &set, before.c_str(), match);
	cache.ForgetLast();
	cache.Find(&texture, std::string(), &set, after.c_str(), match);
	CHECK(match.calls == 3);
}

TEST_CASE("A matched texture ignores its texture set", "[detailmaps]")
{
	Cache cache;
	Texture texture;
	Set first, second;
	CountingMatch match{ .rule = 3 };
	const std::string name = "textures\\stone.dds";

	CHECK(cache.Find(&texture, name, &first, "textures\\other.dds", match) == 3);
	CHECK(cache.Find(&texture, name, &second, "textures\\else.dds", match) == 3);
	CHECK(match.calls == 1);
}

TEST_CASE("A renamed texture and Clear both rematch", "[detailmaps]")
{
	Cache cache;
	Texture texture;
	CountingMatch match;

	cache.Find(&texture, std::string("textures\\a.dds"), nullptr, nullptr, match);
	cache.ForgetLast();
	cache.Find(&texture, std::string("textures\\b.dds"), nullptr, nullptr, match);
	cache.Clear();
	cache.Find(&texture, std::string("textures\\b.dds"), nullptr, nullptr, match);
	CHECK(match.calls == 3);
}
