#include "OSAPI/OSPluginApi.h"

#include "OSAPI/ToolTable.h"
#include "VRAPI/CSpluginapi.h"

#include <string_view>

namespace OSPluginAPI
{
	namespace
	{
		CSPluginAPI::CSInterface001& WindProvider()
		{
			return *static_cast<CSPluginAPI::CSInterface001*>(CSPluginAPI::GetApi(CSPluginAPI::CSInterfaceRevision004));
		}

		struct WindService001 final : IOSWindService001
		{
			bool SampleWind(const CSPluginAPI::WindVector* a_positions, CSPluginAPI::WindSample* a_samples, uint32_t a_count) override
			{
				return WindProvider().SampleWind(a_positions, a_samples, a_count);
			}

			bool SampleWindExcludingHavokImpulses(const CSPluginAPI::WindVector* a_positions, CSPluginAPI::WindSampleWithHavokExclusion* a_samples, uint32_t a_count) override
			{
				return WindProvider().SampleWindExcludingHavokImpulses(a_positions, a_samples, a_count);
			}
		};

		struct OSInterface001 final : IOSInterface001
		{
			uint32_t GetBuildNumber() override { return OSBuildNumber; }

			void* GetService(const char* a_name, uint32_t a_revision) override
			{
				static WindService001 wind;
				if (a_name && std::string_view(a_name) == WindServiceName && a_revision == WindServiceRevision001)
					return static_cast<IOSWindService001*>(&wind);
				return nullptr;
			}

			void ListTools(void* a_sink, WriteFn a_write) override
			{
				if (!a_write)
					return;
				std::string tools = "[]";
				try {
					tools = ToolTable::GetSingleton().List();
				} catch (const std::exception& e) {
					logger::warn("[OS API] Listing tools failed: {}", e.what());
				}
				a_write(a_sink, tools.c_str());
			}

			bool CallTool(const char* a_name, const char* a_argsJson, void* a_sink, WriteFn a_write) override
			{
				if (!a_name)
					return false;
				try {
					return ToolTable::GetSingleton().Call(a_name, a_argsJson, a_sink, a_write);
				} catch (const std::exception& e) {
					logger::warn("[OS API] Tool {} threw: {}", a_name, e.what());
				} catch (...) {
					logger::warn("[OS API] Tool {} threw a non-standard exception", a_name);
				}
				return false;
			}
		};

		OSInterface001 g_interface001;
	}

	void* GetApi(uint32_t a_revision)
	{
		if (a_revision != 0 && a_revision != OSInterfaceRevision001)
			return nullptr;
		return static_cast<IOSInterface001*>(&g_interface001);
	}

	void ModMessageHandler(SKSE::MessagingInterface::Message* a_message)
	{
		if (!a_message || a_message->type != OSMessage::kMessage_GetInterface || !a_message->data || a_message->dataLen < sizeof(OSMessage))
			return;
		auto* message = static_cast<OSMessage*>(a_message->data);
		if (message->structSize < sizeof(OSMessage))
			return;
		message->GetApiFunction = GetApi;
		logger::info("Provided Open Shaders plugin interface to {}", a_message->sender ? a_message->sender : "<unknown>");
	}
}
