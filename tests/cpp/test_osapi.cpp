#include "OSAPI/ToolTable.h"
#include "Utils/RenderTaskQueue.h"

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <cstddef>
#include <string>
#include <thread>

using namespace OSPluginAPI;

namespace
{
	// Frozen copy of the revision-1 consumer view; never update it to match this repo.
	namespace os001
	{
		struct IOSInterface001
		{
			virtual uint32_t GetBuildNumber() = 0;
			virtual void* GetService(const char* name, uint32_t revision) = 0;
			virtual void ListTools(void* sink, WriteFn write) = 0;
			virtual bool CallTool(const char* name, const char* argsJson, void* sink, WriteFn write) = 0;
		};

		struct IOSWindService001
		{
			virtual bool SampleWind(const CSPluginAPI::WindVector* positions, CSPluginAPI::WindSample* samples, uint32_t count) = 0;
			virtual bool SampleWindExcludingHavokImpulses(const CSPluginAPI::WindVector* positions, CSPluginAPI::WindSampleWithHavokExclusion* samples, uint32_t count) = 0;
		};
	}

	struct Captured
	{
		int writes = 0;
		std::string result;
	};

	void Capture(void* a_sink, const char* a_json)
	{
		auto* captured = static_cast<Captured*>(a_sink);
		++captured->writes;
		captured->result = a_json;
	}

	void EchoTool(void* a_ctx, const char* a_argsJson, void* a_sink, WriteFn a_write)
	{
		const auto args = nlohmann::json::parse(a_argsJson);
		a_write(a_sink, nlohmann::json{ { "ctx", *static_cast<int*>(a_ctx) }, { "op", args.at("op") } }.dump().c_str());
	}

	void ReplacementTool(void*, const char*, void* a_sink, WriteFn a_write)
	{
		a_write(a_sink, R"({"replaced":true})");
	}

	struct RecordingProvider final : IOSInterface001
	{
		int lastSlot = -1;
		uint32_t GetBuildNumber() override { return lastSlot = 0, 7; }
		void* GetService(const char*, uint32_t) override { return lastSlot = 1, nullptr; }
		void ListTools(void*, WriteFn) override { lastSlot = 2; }
		bool CallTool(const char*, const char*, void*, WriteFn) override { return lastSlot = 3, true; }
	};

	struct RecordingWind final : IOSWindService001
	{
		int lastSlot = -1;
		bool SampleWind(const CSPluginAPI::WindVector*, CSPluginAPI::WindSample*, uint32_t) override { return lastSlot = 0, true; }
		bool SampleWindExcludingHavokImpulses(const CSPluginAPI::WindVector*, CSPluginAPI::WindSampleWithHavokExclusion*, uint32_t) override { return lastSlot = 1, true; }
	};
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
	consumer.ListTools(nullptr, &Capture);
	CHECK(provider.lastSlot == 2);
	CHECK(consumer.CallTool("x", "{}", nullptr, &Capture));
	CHECK(provider.lastSlot == 3);

	RecordingWind wind;
	auto& windConsumer = *reinterpret_cast<os001::IOSWindService001*>(static_cast<IOSWindService001*>(&wind));
	CHECK(windConsumer.SampleWind(nullptr, nullptr, 0));
	CHECK(wind.lastSlot == 0);
	CHECK(windConsumer.SampleWindExcludingHavokImpulses(nullptr, nullptr, 0));
	CHECK(wind.lastSlot == 1);
}

TEST_CASE("Tool table routes a call to its handler with context and arguments", "[osapi]")
{
	ToolTable table;
	int ctx = 42;
	table.Register("menu/CommunityShaders", R"({"description":"menu"})", &EchoTool, &ctx);

	Captured captured;
	REQUIRE(table.Call("menu/CommunityShaders", R"({"op":"open"})", &captured, &Capture));
	CHECK(captured.writes == 1);
	CHECK(nlohmann::json::parse(captured.result) == nlohmann::json{ { "ctx", 42 }, { "op", "open" } });
}

TEST_CASE("Tool table rejects unknown names and missing writers without writing", "[osapi]")
{
	ToolTable table;
	int ctx = 0;
	table.Register("known", "{}", &EchoTool, &ctx);

	Captured captured;
	CHECK_FALSE(table.Call("unknown", "{}", &captured, &Capture));
	CHECK_FALSE(table.Call("known", R"({"op":"x"})", &captured, nullptr));
	CHECK(captured.writes == 0);
}

TEST_CASE("Tool table ignores unnamed or null registrations and replaces by name", "[osapi]")
{
	ToolTable table;
	table.Register("", "{}", &ReplacementTool, nullptr);
	table.Register("tool", "{}", nullptr, nullptr);
	CHECK(nlohmann::json::parse(table.List()).empty());

	int ctx = 1;
	table.Register("tool", R"({"description":"old"})", &EchoTool, &ctx);
	table.Register("tool", R"({"description":"new"})", &ReplacementTool, nullptr);
	Captured captured;
	REQUIRE(table.Call("tool", "{}", &captured, &Capture));
	CHECK(captured.result == R"({"replaced":true})");
	CHECK(nlohmann::json::parse(table.List())[0]["descriptor"]["description"] == "new");
}

TEST_CASE("Tool table lists tools sorted with parsed descriptors", "[osapi]")
{
	ToolTable table;
	table.Register("openshaders.feature", R"({"description":"features","inputSchema":{"type":"object"}})", &ReplacementTool, nullptr);
	table.Register("inspect/openshaders", "not json", &ReplacementTool, nullptr);

	const auto list = nlohmann::json::parse(table.List());
	REQUIRE(list.size() == 2);
	CHECK(list[0]["name"] == "inspect/openshaders");
	CHECK(list[0]["descriptor"] == "not json");
	CHECK(list[1]["name"] == "openshaders.feature");
	CHECK(list[1]["descriptor"]["inputSchema"]["type"] == "object");
}

TEST_CASE("Render task queue recognizes only the thread that drains it", "[osapi]")
{
	Util::RenderTaskQueue queue;
	CHECK_FALSE(queue.HasConsumer());
	CHECK_FALSE(queue.IsConsumerThread());

	std::thread([&queue] { (void)queue.TakePending(); }).join();
	CHECK(queue.HasConsumer());
	CHECK_FALSE(queue.IsConsumerThread());

	(void)queue.TakePending();
	CHECK(queue.IsConsumerThread());
	bool otherThreadIsConsumer = true;
	std::thread([&] { otherThreadIsConsumer = queue.IsConsumerThread(); }).join();
	CHECK_FALSE(otherThreadIsConsumer);
}
