#include "OSAPI/OSInterface001.h"
#include "Utils/ActionRegistry.h"

#include <catch2/catch_test_macros.hpp>

#include <cstddef>
#include <stdexcept>
#include <string>

using namespace OSPluginAPI;
using Util::Actions::Registry;
using Util::Actions::Result;
using Util::Actions::State;

namespace
{
	// Frozen copy of the revision-1 consumer view; never update it to match this repo.
	namespace os001
	{
		struct IOSInterface001
		{
			virtual uint32_t GetBuildNumber() = 0;
			virtual void* GetService(const char* name, uint32_t revision) = 0;
		};

		struct IOSWindService001
		{
			virtual bool SampleWind(const CSPluginAPI::WindVector* positions, CSPluginAPI::WindSample* samples, uint32_t count) = 0;
			virtual bool SampleWindExcludingHavokImpulses(const CSPluginAPI::WindVector* positions, CSPluginAPI::WindSampleWithHavokExclusion* samples, uint32_t count) = 0;
		};

		struct IOSActionsService001
		{
			virtual uint32_t GetActionCount() = 0;
			virtual const char* GetActionId(uint32_t index) = 0;
			virtual uint32_t GetActionState(const char* id) = 0;
			virtual uint64_t GetStateGeneration() = 0;
			virtual uint32_t RequestActionActive(const char* id, bool active, uint64_t* ticket) = 0;
			virtual uint32_t PollRequest(uint64_t ticket) = 0;
			virtual uint32_t GetHotkeyCount() = 0;
			virtual const char* GetHotkeyId(uint32_t index) = 0;
			virtual bool IsHotkeyEnabled(const char* id) = 0;
			virtual uint32_t SetHotkeyEnabled(const char* plugin, const char* id, bool enabled) = 0;
		};
	}

	struct RecordingProvider final : IOSInterface001
	{
		int lastSlot = -1;
		uint32_t GetBuildNumber() override { return lastSlot = 0, 7; }
		void* GetService(const char*, uint32_t) override { return lastSlot = 1, nullptr; }
	};

	struct RecordingWind final : IOSWindService001
	{
		int lastSlot = -1;
		bool SampleWind(const CSPluginAPI::WindVector*, CSPluginAPI::WindSample*, uint32_t) override { return lastSlot = 0, true; }
		bool SampleWindExcludingHavokImpulses(const CSPluginAPI::WindVector*, CSPluginAPI::WindSampleWithHavokExclusion*, uint32_t) override { return lastSlot = 1, true; }
	};

	struct RecordingActions final : IOSActionsService001
	{
		int lastSlot = -1;
		uint32_t GetActionCount() override { return lastSlot = 0, 0; }
		const char* GetActionId(uint32_t) override { return lastSlot = 1, nullptr; }
		ActionState GetActionState(const char*) override { return lastSlot = 2, ActionState::kActive; }
		uint64_t GetStateGeneration() override { return lastSlot = 3, 0; }
		ActionResult RequestActionActive(const char*, bool, uint64_t*) override { return lastSlot = 4, ActionResult::kPending; }
		ActionResult PollRequest(uint64_t) override { return lastSlot = 5, ActionResult::kOk; }
		uint32_t GetHotkeyCount() override { return lastSlot = 6, 0; }
		const char* GetHotkeyId(uint32_t) override { return lastSlot = 7, nullptr; }
		bool IsHotkeyEnabled(const char*) override { return lastSlot = 8, true; }
		ActionResult SetHotkeyEnabled(const char*, const char*, bool) override { return lastSlot = 9, ActionResult::kOk; }
	};

	struct Toggle
	{
		bool active = false;
		int sets = 0;
	};

	void AddToggle(Registry& a_registry, std::string_view a_id, Toggle& a_toggle)
	{
		a_registry.RegisterAction(
			a_id, [&a_toggle] { return a_toggle.active ? State::Active : State::Inactive; },
			[&a_toggle](bool a_active) {
				++a_toggle.sets;
				a_toggle.active = a_active;
				return true;
			});
	}
}

TEST_CASE("OSAP message layout is fixed", "[osapi][abi]")
{
	STATIC_REQUIRE(OSMessage::kMessage_GetInterface == 0x4F534150);
	STATIC_REQUIRE(offsetof(OSMessage, structSize) == 0);
	STATIC_REQUIRE(offsetof(OSMessage, messageVersion) == 4);
	STATIC_REQUIRE(offsetof(OSMessage, GetApiFunction) == 8);
	STATIC_REQUIRE(OSInterfaceRevision == OSInterfaceRevision001);
	OSMessage message;
	CHECK(message.structSize == sizeof(OSMessage));
	CHECK(message.messageVersion == 1);
	CHECK(message.GetApiFunction == nullptr);
}

TEST_CASE("Revision-1 consumers reach each OSAP slot", "[osapi][abi]")
{
	RecordingProvider provider;
	auto& consumer = *reinterpret_cast<os001::IOSInterface001*>(static_cast<IOSInterface001*>(&provider));
	CHECK(consumer.GetBuildNumber() == 7);
	CHECK(provider.lastSlot == 0);
	CHECK(consumer.GetService("os.wind", 1) == nullptr);
	CHECK(provider.lastSlot == 1);

	RecordingWind wind;
	auto& windConsumer = *reinterpret_cast<os001::IOSWindService001*>(static_cast<IOSWindService001*>(&wind));
	CHECK(windConsumer.SampleWind(nullptr, nullptr, 0));
	CHECK(wind.lastSlot == 0);
	CHECK(windConsumer.SampleWindExcludingHavokImpulses(nullptr, nullptr, 0));
	CHECK(wind.lastSlot == 1);
}

TEST_CASE("Revision-1 consumers reach each os.actions slot", "[osapi][abi]")
{
	STATIC_REQUIRE(static_cast<uint32_t>(ActionState::kActive) == 2);
	STATIC_REQUIRE(static_cast<uint32_t>(ActionResult::kFailed) == 7);
	RecordingActions actions;
	auto& consumer = *reinterpret_cast<os001::IOSActionsService001*>(static_cast<IOSActionsService001*>(&actions));
	int slot = 0;
	const auto check = [&](auto&& a_call) {
		a_call();
		CHECK(actions.lastSlot == slot++);
	};
	uint64_t ticket = 0;
	check([&] { consumer.GetActionCount(); });
	check([&] { consumer.GetActionId(0); });
	check([&] { CHECK(consumer.GetActionState("x") == 2); });
	check([&] { consumer.GetStateGeneration(); });
	check([&] { CHECK(consumer.RequestActionActive("x", true, &ticket) == 1); });
	check([&] { consumer.PollRequest(1); });
	check([&] { consumer.GetHotkeyCount(); });
	check([&] { consumer.GetHotkeyId(0); });
	check([&] { consumer.IsHotkeyEnabled("x"); });
	check([&] { consumer.SetHotkeyEnabled("p", "x", false); });
}

TEST_CASE("Actions publish state only when pumped", "[osapi][actions]")
{
	Registry registry;
	Toggle menu;
	AddToggle(registry, "menu.main", menu);
	REQUIRE(registry.ActionCount() == 1);
	CHECK(std::string(registry.ActionId(0)) == "menu.main");
	CHECK(registry.ActionId(1) == nullptr);
	CHECK(registry.GetState("menu.main") == State::Unavailable);

	registry.Pump();
	CHECK(registry.GetState("menu.main") == State::Inactive);
	const auto generation = registry.StateGeneration();
	registry.Pump();
	CHECK(registry.StateGeneration() == generation);

	menu.active = true;
	registry.Pump();
	CHECK(registry.GetState("menu.main") == State::Active);
	CHECK(registry.StateGeneration() == generation + 1);
	CHECK(registry.GetState("missing") == State::Unavailable);
}

TEST_CASE("Action requests apply on the next pump and report through their ticket", "[osapi][actions]")
{
	Registry registry;
	Toggle editor;
	AddToggle(registry, "menu.editor", editor);
	uint64_t ticket = 0;
	CHECK(registry.RequestActive("menu.editor", true, ticket) == Result::Unavailable);
	registry.Pump();

	REQUIRE(registry.RequestActive("menu.editor", true, ticket) == Result::Pending);
	CHECK(ticket != 0);
	CHECK(editor.sets == 0);
	CHECK(registry.Poll(ticket) == Result::Pending);
	registry.Pump();
	CHECK(editor.sets == 1);
	CHECK(registry.Poll(ticket) == Result::Ok);
	CHECK(registry.GetState("menu.editor") == State::Active);

	CHECK(registry.RequestActive("missing", true, ticket) == Result::UnknownId);
	CHECK(registry.Poll(0) == Result::InvalidArgs);
	CHECK(registry.Poll(9999) == Result::InvalidArgs);
}

TEST_CASE("A ticket being applied polls as pending", "[osapi][actions]")
{
	Registry registry;
	uint64_t first = 0;
	uint64_t second = 0;
	Result secondDuringSet = Result::Ok;
	registry.RegisterAction(
		"menu.main", [] { return State::Inactive; },
		[&](bool) {
			secondDuringSet = registry.Poll(second);
			return true;
		});
	registry.Pump();
	REQUIRE(registry.RequestActive("menu.main", true, first) == Result::Pending);
	REQUIRE(registry.RequestActive("menu.main", false, second) == Result::Pending);
	registry.Pump();
	CHECK(secondDuringSet == Result::Pending);
	CHECK(registry.Poll(first) == Result::Ok);
	CHECK(registry.Poll(second) == Result::Ok);
}

TEST_CASE("Action requests are bounded and results expire", "[osapi][actions]")
{
	Registry registry;
	Toggle toggle;
	AddToggle(registry, "effects.enabled", toggle);
	registry.Pump();

	uint64_t first = 0;
	REQUIRE(registry.RequestActive("effects.enabled", true, first) == Result::Pending);
	uint64_t ticket = 0;
	for (std::size_t i = 1; i < Registry::kMaxPendingRequests; ++i)
		REQUIRE(registry.RequestActive("effects.enabled", i % 2 == 0, ticket) == Result::Pending);
	CHECK(registry.RequestActive("effects.enabled", true, ticket) == Result::QueueFull);

	registry.Pump();
	CHECK(registry.Poll(first) == Result::Ok);
	for (uint64_t i = 0; i <= Registry::kResultLifetimePumps; ++i)
		registry.Pump();
	CHECK(registry.Poll(first) == Result::Expired);
}

TEST_CASE("Action callbacks that fail or throw are reported, not propagated", "[osapi][actions]")
{
	Registry registry;
	registry.RegisterAction("refuses", [] { return State::Inactive; }, [](bool) { return false; });
	registry.RegisterAction("throws", [] { return State::Inactive; }, [](bool) -> bool { throw std::runtime_error("boom"); });
	int readFailures = 0;
	registry.RegisterAction("badRead", []() -> State { throw std::runtime_error("read"); }, [](bool) { return true; });
	registry.RegisterAction("", [] { return State::Active; }, [](bool) { return true; });
	CHECK(registry.ActionCount() == 3);

	const auto onError = [&](std::string_view a_id, std::string_view) { readFailures += a_id == "badRead"; };
	registry.Pump(onError);
	registry.Pump(onError);
	CHECK(readFailures == 1);
	CHECK(registry.GetState("badRead") == State::Unavailable);

	uint64_t refused = 0;
	uint64_t threw = 0;
	REQUIRE(registry.RequestActive("refuses", true, refused) == Result::Pending);
	REQUIRE(registry.RequestActive("throws", true, threw) == Result::Pending);
	registry.Pump(onError);
	CHECK(registry.Poll(refused) == Result::Unavailable);
	CHECK(registry.Poll(threw) == Result::Failed);
}

TEST_CASE("A hotkey stays suppressed while any plugin disables it", "[osapi][actions]")
{
	Registry registry;
	registry.RegisterHotkey("ToggleKey");
	registry.RegisterHotkey("ToggleKey");
	REQUIRE(registry.HotkeyCount() == 1);
	CHECK(std::string(registry.HotkeyId(0)) == "ToggleKey");
	CHECK(registry.IsHotkeyEnabled("ToggleKey"));

	CHECK(registry.SetHotkeyEnabled("RisaMenu", "ToggleKey", false) == Result::Ok);
	CHECK(registry.SetHotkeyEnabled("OtherMod", "ToggleKey", false) == Result::Ok);
	CHECK_FALSE(registry.IsHotkeyEnabled("ToggleKey"));
	CHECK(registry.SetHotkeyEnabled("RisaMenu", "ToggleKey", true) == Result::Ok);
	CHECK_FALSE(registry.IsHotkeyEnabled("ToggleKey"));
	CHECK(registry.SetHotkeyEnabled("OtherMod", "ToggleKey", true) == Result::Ok);
	CHECK(registry.IsHotkeyEnabled("ToggleKey"));

	CHECK(registry.SetHotkeyEnabled("", "ToggleKey", false) == Result::InvalidArgs);
	CHECK(registry.SetHotkeyEnabled("RisaMenu", "Missing", false) == Result::UnknownId);
	CHECK(registry.IsHotkeyEnabled("Missing"));
}
