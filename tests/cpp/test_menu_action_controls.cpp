#include "Menu/MenuActionControls.h"

#include <catch2/catch_test_macros.hpp>

namespace
{
	enum class State
	{
		Unavailable,
		Inactive,
		Active
	};
}

TEST_CASE("Menu action hotkeys are independent of the action state")
{
	CSPluginAPI::MenuActionControls<State, 6> controls;
	REQUIRE(controls.IsHotkeyEnabled(0));
	REQUIRE(controls.SetHotkeyEnabled(0, false));
	REQUIRE(controls.SetHotkeyEnabled(4, false));
	controls.Publish(0, State::Active);
	CHECK(controls.Read(0) == State::Active);
	CHECK_FALSE(controls.IsHotkeyEnabled(0));
	CHECK_FALSE(controls.IsHotkeyEnabled(4));
	CHECK(controls.IsHotkeyEnabled(1));
	REQUIRE(controls.SetHotkeyEnabled(0, true));
	CHECK(controls.IsHotkeyEnabled(0));
	CHECK_FALSE(controls.IsHotkeyEnabled(4));
	CHECK(controls.Read(0) == State::Active);
	controls.Publish(0, State::Inactive);
	CHECK(controls.Read(0) == State::Inactive);
}

TEST_CASE("Menu actions reject invalid slots and start unavailable before the first snapshot")
{
	CSPluginAPI::MenuActionControls<State, 6> controls;
	CHECK(controls.Read(5) == State::Unavailable);
	CHECK(controls.Read(6) == State::Unavailable);
	CHECK_FALSE(controls.IsHotkeyEnabled(6));
	CHECK_FALSE(controls.SetHotkeyEnabled(6, false));
	controls.Publish(6, State::Active);
	CHECK(controls.Read(6) == State::Unavailable);
	CHECK(controls.IsHotkeyEnabled(5));
}
