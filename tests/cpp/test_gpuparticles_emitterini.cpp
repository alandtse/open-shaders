#include "Features/GPUParticles/EmitterIni.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <initializer_list>
#include <map>
#include <string>
#include <utility>

using namespace GPUParticlesRuntime;

namespace
{
	struct Ini
	{
		std::map<std::pair<std::string, std::string>, std::string> values;
		const char* operator()(const char* a_section, const char* a_key) const
		{
			const auto found = values.find({ a_section, a_key });
			return found == values.end() ? nullptr : found->second.c_str();
		}
	};

	Ini FirePillar()
	{
		return { { { { "Emitter", "Name" }, "fire_pillar" }, { { "Emitter", "MaxParticles" }, "4096" }, { { "Emitter", "BlendMode" }, "Additive" },
			{ { "Emitter", "RenderMode" }, "Billboard" }, { { "Emission", "SpawnRate" }, "256" }, { { "Emission", "MaxSpawnPerFrame" }, "64" },
			{ { "Life", "LifeMin" }, "0.5" }, { { "Life", "LifeMax" }, "2.0" }, { { "Shape", "Type" }, "Sphere" }, { { "Shape", "Radius" }, "16.0" },
			{ { "Velocity", "SpeedMin" }, "40.0" }, { { "Velocity", "SpeedMax" }, "80.0" }, { { "Velocity", "Direction" }, "0.0, 0.0, 1.0" },
			{ { "Velocity", "Spread" }, "0.5" }, { { "Forces", "Gravity" }, "0.0, 0.0, -98.0" }, { { "Appearance", "Size0" }, "24.0" },
			{ { "Appearance", "Size1" }, "22.0" }, { { "Appearance", "Size2" }, "12.0" }, { { "Appearance", "Size3" }, "2.0" },
			{ { "Appearance", "Color0" }, "255, 200, 120, 255" }, { { "Appearance", "Color3" }, "255, 20, 10, 0" }, { { "Appearance", "Softness" }, "24.0" } } };
	}
}

TEST_CASE("the shipped fire pillar reads as written", "[gpuparticles]")
{
	const auto parsed = ParseEmitter(FirePillar());
	REQUIRE(parsed);
	CHECK(parsed->summary.name == "fire_pillar");
	CHECK(parsed->summary.requestedQuota == 4096u);
	CHECK(parsed->look.additive);
	CHECK(parsed->params.rate == 256.0f);
	CHECK(parsed->params.maxPerFrame == 64u);
	CHECK(parsed->params.lifeMin == 0.5f);
	CHECK(parsed->params.lifeMax == 2.0f);
	CHECK(parsed->summary.lifeMax == 2.0f);
	CHECK(parsed->params.shapeType == 0u);
	CHECK(parsed->params.shapeMode == 1u);
	CHECK(parsed->params.radius == 16.0f);
	CHECK(parsed->params.gravity[2] == -98.0f);
	CHECK(parsed->params.direction[2] == 1.0f);
	CHECK(parsed->look.size == std::array<float, 4>{ 24.0f, 22.0f, 12.0f, 2.0f });
	CHECK(parsed->look.color[0][1] == Catch::Approx(200.0f / 255.0f));
	CHECK(parsed->look.color[3][3] == 0.0f);
	CHECK(parsed->look.softness == 24.0f);
}

TEST_CASE("an emitter this build cannot draw is refused, never half read", "[gpuparticles]")
{
	auto ini = FirePillar();
	ini.values.erase({ "Emitter", "Name" });
	CHECK_FALSE(ParseEmitter(ini));

	for (const char* mode : { "Ribbon", "Mesh", "Volume", "CrossBillboard" }) {
		ini = FirePillar();
		ini.values[{ "Emitter", "RenderMode" }] = mode;
		CHECK_FALSE(ParseEmitter(ini));
	}
	for (const char* shape : { "Mesh", "PointCloud", "Torus" }) {
		ini = FirePillar();
		ini.values[{ "Shape", "Type" }] = shape;
		CHECK_FALSE(ParseEmitter(ini));
	}
	ini = FirePillar();
	ini.values[{ "Emitter", "BlendMode" }] = "Opaque";
	CHECK_FALSE(ParseEmitter(ini));
}

TEST_CASE("bad numbers keep their defaults and ranges hold", "[gpuparticles]")
{
	auto ini = FirePillar();
	ini.values[{ "Emission", "SpawnRate" }] = "fast";
	ini.values[{ "Life", "LifeMin" }] = "nan";
	ini.values[{ "Life", "LifeMax" }] = "-3";
	ini.values[{ "Velocity", "Spread" }] = "7";
	ini.values[{ "Emitter", "MaxParticles" }] = "0";
	ini.values[{ "Forces", "Gravity" }] = "0, 0";
	const auto parsed = ParseEmitter(ini);
	REQUIRE(parsed);
	CHECK(parsed->params.rate == 0.0f);
	CHECK(parsed->params.lifeMin == 1.0f);
	CHECK(parsed->params.lifeMax >= parsed->params.lifeMin);
	CHECK(parsed->params.spread == 1.0f);
	CHECK(parsed->summary.requestedQuota == 1u);
	CHECK(parsed->params.gravity[2] == 0.0f);
}

TEST_CASE("shape forms the fork accepts", "[gpuparticles]")
{
	auto ini = FirePillar();
	ini.values[{ "Shape", "Type" }] = "cone";
	ini.values[{ "Shape", "Height" }] = "100";
	ini.values[{ "Shape", "Angle" }] = "45";
	ini.values[{ "Shape", "Mode" }] = "Volume|Surface";
	auto parsed = ParseEmitter(ini);
	REQUIRE(parsed);
	CHECK(parsed->params.shapeType == 2u);
	CHECK(parsed->params.radius == Catch::Approx(100.0f));
	CHECK(parsed->params.shapeMode == 3u);

	ini = FirePillar();
	ini.values[{ "Shape", "Type" }] = "Point";
	parsed = ParseEmitter(ini);
	REQUIRE(parsed);
	CHECK(parsed->params.radius == 0.0f);

	ini = FirePillar();
	ini.values[{ "Shape", "Type" }] = "Box";
	ini.values[{ "Shape", "HalfExtents" }] = "8, -2, 16";
	ini.values[{ "Shape", "Mode" }] = "Surface";
	parsed = ParseEmitter(ini);
	REQUIRE(parsed);
	CHECK(parsed->params.halfExtents[1] == 0.0f);
	CHECK(parsed->params.shapeMode == 2u);
}

TEST_CASE("start and end keys expand before the four keys override", "[gpuparticles]")
{
	Ini ini{ { { { "Emitter", "Name" }, "two_keys" }, { { "Appearance", "SizeStart" }, "10" }, { { "Appearance", "SizeEnd" }, "4" },
		{ { "Appearance", "Size2" }, "7" }, { { "Appearance", "ColorStart" }, "255, 0, 0" }, { { "Appearance", "ColorEnd" }, "0, 0, 255, 128" },
		{ { "Appearance", "Color1" }, "0, 255" } } };
	const auto parsed = ParseEmitter(ini);
	REQUIRE(parsed);
	CHECK(parsed->look.size == std::array<float, 4>{ 10.0f, 10.0f, 7.0f, 4.0f });
	CHECK(parsed->look.color[0] == std::array<float, 4>{ 1.0f, 0.0f, 0.0f, 1.0f });
	CHECK(parsed->look.color[1] == parsed->look.color[0]);
	CHECK(parsed->look.color[3][2] == 1.0f);
	CHECK(parsed->look.color[3][3] == Catch::Approx(128.0f / 255.0f));
	CHECK_FALSE(parsed->look.additive == false);
}

TEST_CASE("shape mode tokens match whole words in any case", "[gpuparticles]")
{
	for (const auto& [mode, expected] : std::initializer_list<std::pair<const char*, uint32_t>>{
			 { "SURFACE", 2u }, { "volume | SURFACE", 3u }, { "Volume, Surface", 3u }, { "both", 3u }, { "Surfaces", 1u }, { "", 1u } }) {
		auto ini = FirePillar();
		ini.values[{ "Shape", "Mode" }] = mode;
		const auto parsed = ParseEmitter(ini);
		REQUIRE(parsed);
		CHECK(parsed->params.shapeMode == expected);
	}
}
