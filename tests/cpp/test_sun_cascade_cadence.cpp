// Unit tests for SunCascadeCadence::Planner, which decides when a sun cascade past the first keeps last frame's map.

#include "Features/LightLimitFix/SunCascadeCadence.h"

#include <catch2/catch_test_macros.hpp>

#include <cmath>
#include <cstdint>
#include <limits>

using SunCascadeCadence::Box;
using SunCascadeCadence::Planner;
using SunCascadeCadence::Rules;
using SunCascadeCadence::View;

namespace
{
	View TwoCascades()
	{
		View view;
		view.light = 0x1000;
		view.cell = 0x2000;
		view.count = 2;
		view.rotation = { 1, 0, 0, 0, 1, 0, 0, 0, 1 };
		view.frustum = { -1, 1, 1, -1, 5, 10000 };
		view.cameras = { 0x3000, 0x3100 };
		view.slots = { 2ull << 32 | 0, 2ull << 32 | 1 };
		view.lightAxis = { { { 0.3f, 0.2f, -0.9f }, { 0.3f, 0.2f, -0.9f } } };
		view.splitStarts = { 0, 2400 };
		view.splitEnds = { 2500, 10240 };
		view.shadowDistance = 10240;
		return view;
	}

	// A box far larger than any view slice in these tests.
	Box Covering()
	{
		Box box;
		box.rotation = { 1, 0, 0, 0, 1, 0, 0, 0, 1 };
		box.frustum = { -40000, 40000, 40000, -40000, -40000, 40000 };
		return box;
	}

	// One frame as the engine runs it: plan, then every cascade that did not keep is drawn.
	uint32_t Frame(Planner& a_planner, const Rules& a_rules, const View& a_view, const Box& a_box = Covering())
	{
		const auto keep = a_planner.Plan(a_rules, a_view);
		for (uint32_t i = 0; i < a_view.count; ++i)
			if (!(keep >> i & 1))
				a_planner.Rendered(i, a_view, a_box);
		return keep;
	}

	View ThreeCascades()
	{
		auto view = TwoCascades();
		view.count = 3;
		view.cameras = { 0x3000, 0x3100, 0x3200 };
		view.slots = { 2ull << 32 | 0, 2ull << 32 | 1, 2ull << 32 | 2 };
		view.lightAxis = { { view.lightAxis[0], view.lightAxis[0], view.lightAxis[0] } };
		view.splitStarts = { 0, 2900, 5900 };
		view.splitEnds = { 3000, 6000, 10240 };
		return view;
	}
}

TEST_CASE("The first cascade never keeps its map", "[SunCascadeCadence]")
{
	Planner planner;
	Rules rules;
	const auto view = TwoCascades();
	for (int i = 0; i < 20; ++i)
		CHECK((Frame(planner, rules, view) & 1u) == 0);
}

TEST_CASE("The far cascade draws once every interval while nothing changes", "[SunCascadeCadence]")
{
	Planner planner;
	Rules rules;
	const auto view = TwoCascades();
	Frame(planner, rules, view);  // learns the cascade count
	Frame(planner, rules, view);  // first draw of both
	int drawn = 0;
	for (int i = 0; i < 40; ++i)
		drawn += (Frame(planner, rules, view) & 2u) ? 0 : 1;
	CHECK(drawn == 10);
}

TEST_CASE("An interval of 1 redraws every frame", "[SunCascadeCadence]")
{
	Planner planner;
	Rules rules;
	rules.farInterval = 1;
	const auto view = TwoCascades();
	for (int i = 0; i < 10; ++i)
		CHECK(Frame(planner, rules, view) == 0);
}

TEST_CASE("Moving, turning, a zoom, a new cell, camera, slot or light, or a sun turn redraws a kept cascade at once", "[SunCascadeCadence]")
{
	Rules rules;
	const auto base = TwoCascades();
	auto moved = base;
	moved.eye.x += 100;
	auto turned = base;
	turned.rotation = { 0.99f, -0.14f, 0, 0.14f, 0.99f, 0, 0, 0, 1 };  // about 8 degrees
	auto cell = base;
	cell.cell = 0x2100;
	auto sun = base;
	sun.lightAxis[1] = { 0.32f, 0.2f, -0.9f };
	auto slot = base;
	slot.slots[1] = 2ull << 32 | 2;
	auto zoom = base;
	zoom.frustum = { -0.8f, 0.8f, 0.8f, -0.8f, 5, 10000 };
	auto camera = base;
	camera.cameras[1] = 0x3400;
	auto light = base;
	light.light = 0x1100;
	for (const auto* changed : { &moved, &turned, &cell, &sun, &slot, &zoom, &camera, &light }) {
		Planner planner;
		Frame(planner, rules, base);
		Frame(planner, rules, base);
		CHECK((Frame(planner, rules, base) & 2u) != 0);
		CHECK((Frame(planner, rules, *changed) & 2u) == 0);
	}
}

TEST_CASE("A small move keeps the far cascade", "[SunCascadeCadence]")
{
	Planner planner;
	Rules rules;
	auto view = TwoCascades();
	Frame(planner, rules, view);
	Frame(planner, rules, view);
	view.eye.x += 10;
	CHECK((Frame(planner, rules, view) & 2u) != 0);
}

TEST_CASE("A turn the kept map does not cover redraws even under the turn limit", "[SunCascadeCadence]")
{
	Rules rules;
	auto view = TwoCascades();
	view.frustum = { -1, 1, 1, -1, 5, 20000 };
	Box fitted;  // exactly around cascade 1's slice of the straight-ahead view
	fitted.rotation = { 1, 0, 0, 0, 1, 0, 0, 0, 1 };
	fitted.frustum = { -10240, 10240, 10240, -10240, 2400, 10240 };
	Planner planner;
	Frame(planner, rules, view, fitted);
	Frame(planner, rules, view, fitted);
	CHECK((Frame(planner, rules, view, fitted) & 2u) != 0);
	const float s = std::sin(0.01745f), c = std::cos(0.01745f);  // one degree of yaw
	view.rotation = { c, -s, 0, s, c, 0, 0, 0, 1 };
	CHECK(SunCascadeCadence::TurnCosine(TwoCascades().rotation, view.rotation) >= rules.minTurnCosine);
	CHECK((Frame(planner, rules, view, fitted) & 2u) == 0);
}

TEST_CASE("A slice corner the drawn box already left out still keeps; one that moves farther out redraws", "[SunCascadeCadence]")
{
	Rules rules;
	auto view = TwoCascades();
	view.frustum = { -1, 1, 1, -1, 5, 20000 };
	Box fitted;  // around cascade 1's slice, its left side 22 units short as the engine fits a high sun
	fitted.rotation = { 1, 0, 0, 0, 1, 0, 0, 0, 1 };
	fitted.frustum = { -10218, 10240, 10240, -10240, 2400, 10240 };
	Planner planner;
	Frame(planner, rules, view, fitted);
	CHECK((Frame(planner, rules, view, fitted) & 2u) != 0);
	CHECK((Frame(planner, rules, view, fitted) & 2u) != 0);
	view.eye.z = -40.0f;  // the same slice 40 units farther past that side
	CHECK((Frame(planner, rules, view, fitted) & 2u) == 0);
}

TEST_CASE("A corner outside the box is judged against the same corner when drawn, not another", "[SunCascadeCadence]")
{
	auto view = TwoCascades();
	view.frustum = { -1, 1, 1, -1, 5, 20000 };
	Box fitted;  // the two far left corners 30 units past the left side, every other corner inside
	fitted.rotation = { 1, 0, 0, 0, 1, 0, 0, 0, 1 };
	fitted.frustum = { -10210, 10240, 10240, -10240, 2400, 10240 };
	const auto now = SunCascadeCadence::Overflow(view, 1, fitted);
	CHECK(SunCascadeCadence::Covers(view, 1, fitted, now));
	auto drawn = now;  // drawn with those two corners inside and a near left corner 40 past the left side instead
	std::size_t outside = 0;
	for (std::size_t corner = 0; corner < 8; ++corner) {
		if (now[corner * 6 + 2] > 0) {
			drawn[corner * 6 + 2] = -1;
			++outside;
		}
	}
	CHECK(outside == 2);
	drawn[0 * 6 + 2] = 40;
	CHECK_FALSE(SunCascadeCadence::Covers(view, 1, fitted, drawn));
}

TEST_CASE("A non-finite slice or box keeps nothing", "[SunCascadeCadence]")
{
	Rules rules;
	Planner planner;
	auto view = TwoCascades();
	Frame(planner, rules, view);
	CHECK((Frame(planner, rules, view) & 2u) != 0);
	view.splitStarts[1] = std::numeric_limits<float>::quiet_NaN();
	CHECK((Frame(planner, rules, view) & 2u) == 0);

	Planner other;
	auto box = Covering();
	box.rotation[0] = std::numeric_limits<float>::quiet_NaN();
	Frame(other, rules, TwoCascades(), box);
	CHECK((Frame(other, rules, TwoCascades(), box) & 2u) == 0);
}

TEST_CASE("A cascade whose end moved outward redraws", "[SunCascadeCadence]")
{
	Planner planner;
	Rules rules;
	auto view = TwoCascades();
	Frame(planner, rules, view);
	Frame(planner, rules, view);
	view.splitEnds[1] = 20000;
	CHECK((Frame(planner, rules, view) & 2u) == 0);
}

TEST_CASE("A farther shadow distance redraws the last cascade", "[SunCascadeCadence]")
{
	Planner planner;
	Rules rules;
	auto view = TwoCascades();
	Frame(planner, rules, view);
	Frame(planner, rules, view);
	view.shadowDistance = 20000;
	CHECK((Frame(planner, rules, view) & 2u) == 0);
}

TEST_CASE("A non-finite recorded sun direction never keeps", "[SunCascadeCadence]")
{
	Planner planner;
	Rules rules;
	auto view = TwoCascades();
	Frame(planner, rules, view);
	auto broken = view;
	broken.lightAxis[1] = { std::numeric_limits<float>::infinity(), 0, 0 };
	planner.Rendered(1, broken, Covering());
	view.lightAxis[1] = { 1, 0, 0 };
	CHECK((Frame(planner, rules, view) & 2u) == 0);
}

TEST_CASE("A change in the cascade count forgets every kept map", "[SunCascadeCadence]")
{
	Planner planner;
	Rules rules;
	auto view = TwoCascades();
	Frame(planner, rules, view);
	Frame(planner, rules, view);
	view.count = 3;
	CHECK(Frame(planner, rules, view) == 0);
}

TEST_CASE("Forget makes the next frame redraw", "[SunCascadeCadence]")
{
	Planner planner;
	Rules rules;
	const auto view = TwoCascades();
	Frame(planner, rules, view);
	Frame(planner, rules, view);
	planner.Forget(~0u);
	CHECK(Frame(planner, rules, view) == 0);
}

TEST_CASE("The far cascade waits exactly the slider's frames", "[SunCascadeCadence]")
{
	Rules rules;
	const auto view = TwoCascades();
	for (uint32_t interval = 2; interval <= 8; ++interval) {
		rules.farInterval = interval;
		CHECK(SunCascadeCadence::Interval(rules, view, 1) == interval);
	}
}

TEST_CASE("With three cascades only the last waits the slider's frames", "[SunCascadeCadence]")
{
	Planner planner;
	Rules rules;
	const auto view = ThreeCascades();
	CHECK(SunCascadeCadence::Interval(rules, view, 0) == 1);
	CHECK(SunCascadeCadence::Interval(rules, view, 1) == 1);
	CHECK(SunCascadeCadence::Interval(rules, view, 2) == 4);
	Frame(planner, rules, view);
	int drawn = 0;
	for (int i = 0; i < 40; ++i) {
		const auto keep = Frame(planner, rules, view);
		CHECK((keep & 3u) == 0);
		drawn += (keep & 4u) ? 0 : 1;
	}
	CHECK(drawn == 10);
}

TEST_CASE("At high frame rates the far cascade may wait its age limit instead of its frames", "[SunCascadeCadence]")
{
	const auto drawsIn100 = [](float a_frameMs, uint32_t a_interval = 4) {
		Planner planner;
		Rules rules;
		rules.farInterval = a_interval;
		auto view = TwoCascades();
		view.frameMs = a_frameMs;
		Frame(planner, rules, view);
		Frame(planner, rules, view);
		int drawn = 0;
		for (int i = 0; i < 100; ++i)
			drawn += (Frame(planner, rules, view) & 2u) ? 0 : 1;
		return drawn;
	};
	CHECK(drawsIn100(2.0f) == 4);    // every 25 frames
	CHECK(drawsIn100(1.0f) == 3);    // every 32 frames, the frame cap
	CHECK(drawsIn100(20.0f) == 25);  // the slider's 4 frames
	CHECK(drawsIn100(0.0f) == 25);   // no frame time: the slider's frames
	CHECK(drawsIn100(5.0f, 1) == 100);
}

TEST_CASE("A long frame ends the age limit's extra wait", "[SunCascadeCadence]")
{
	Planner planner;
	Rules rules;
	auto view = TwoCascades();
	view.frameMs = 5.0f;
	Frame(planner, rules, view);
	Frame(planner, rules, view);
	int redrawnAt = 0;
	for (int age = 2; age <= 10 && !redrawnAt; ++age)
		if (!(Frame(planner, rules, view) & 2u))
			redrawnAt = age;
	CHECK(redrawnAt == 10);
	CHECK((Frame(planner, rules, view) & 2u) != 0);
	CHECK((Frame(planner, rules, view) & 2u) != 0);
	CHECK((Frame(planner, rules, view) & 2u) != 0);
	view.frameMs = 40.0f;
	CHECK((Frame(planner, rules, view) & 2u) == 0);
}

TEST_CASE("A kept far cascade at 200 fps draws once every ten frames", "[SunCascadeCadence]")
{
	Planner planner;
	Rules rules;
	auto view = TwoCascades();
	view.frameMs = 5.0f;
	Frame(planner, rules, view);
	Frame(planner, rules, view);
	int drawn = 0;
	for (int i = 0; i < 40; ++i)
		drawn += (Frame(planner, rules, view) & 2u) ? 0 : 1;
	CHECK(drawn == 4);
}

TEST_CASE("A non-finite view keeps nothing", "[SunCascadeCadence]")
{
	Planner planner;
	Rules rules;
	auto view = TwoCascades();
	Frame(planner, rules, view);
	Frame(planner, rules, view);
	view.eye.x = std::numeric_limits<float>::quiet_NaN();
	CHECK(Frame(planner, rules, view) == 0);
}
