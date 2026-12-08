#include "OSAPI/OSPluginApi.h"

#include "Utils/ActionRegistry.h"
#include "VRAPI/CSpluginapi.h"

#include <string_view>

namespace OSPluginAPI
{
	namespace
	{
		CSPluginAPI::CSInterface001* WindProvider()
		{
			return static_cast<CSPluginAPI::CSInterface001*>(CSPluginAPI::GetApi(CSPluginAPI::CSInterfaceRevision004));
		}

		struct WindService001 final : IOSWindService001
		{
			bool SampleWind(const CSPluginAPI::WindVector* a_positions, CSPluginAPI::WindSample* a_samples, uint32_t a_count) override
			{
				auto* provider = WindProvider();
				return provider && provider->SampleWind(a_positions, a_samples, a_count);
			}

			bool SampleWindExcludingHavokImpulses(const CSPluginAPI::WindVector* a_positions, CSPluginAPI::WindSampleWithHavokExclusion* a_samples, uint32_t a_count) override
			{
				auto* provider = WindProvider();
				return provider && provider->SampleWindExcludingHavokImpulses(a_positions, a_samples, a_count);
			}
		};

		using Util::Actions::Registry;

		static_assert(static_cast<uint32_t>(Util::Actions::State::Active) == static_cast<uint32_t>(ActionState::kActive));
		static_assert(static_cast<uint32_t>(Util::Actions::Result::Failed) == static_cast<uint32_t>(ActionResult::kFailed));

		std::string_view Name(const char* a_name)
		{
			return a_name ? std::string_view(a_name) : std::string_view{};
		}

		struct ActionsService001 final : IOSActionsService001
		{
			uint32_t GetActionCount() override { return static_cast<uint32_t>(Registry::GetSingleton().ActionCount()); }
			const char* GetActionId(uint32_t a_index) override { return Registry::GetSingleton().ActionId(a_index); }
			ActionState GetActionState(const char* a_id) override { return static_cast<ActionState>(Registry::GetSingleton().GetState(Name(a_id))); }
			uint64_t GetStateGeneration() override { return Registry::GetSingleton().StateGeneration(); }

			ActionResult RequestActionActive(const char* a_id, bool a_active, uint64_t* o_ticket) override
			{
				if (!o_ticket)
					return ActionResult::kInvalidArgs;
				uint64_t ticket = 0;
				const auto result = Registry::GetSingleton().RequestActive(Name(a_id), a_active, ticket);
				*o_ticket = ticket;
				return static_cast<ActionResult>(result);
			}

			ActionResult PollRequest(uint64_t a_ticket) override { return static_cast<ActionResult>(Registry::GetSingleton().Poll(a_ticket)); }
			uint32_t GetHotkeyCount() override { return static_cast<uint32_t>(Registry::GetSingleton().HotkeyCount()); }
			const char* GetHotkeyId(uint32_t a_index) override { return Registry::GetSingleton().HotkeyId(a_index); }
			bool IsHotkeyEnabled(const char* a_id) override { return Registry::GetSingleton().IsHotkeyEnabled(Name(a_id)); }

			ActionResult SetHotkeyEnabled(const char* a_pluginName, const char* a_id, bool a_enabled) override
			{
				return static_cast<ActionResult>(Registry::GetSingleton().SetHotkeyEnabled(Name(a_pluginName), Name(a_id), a_enabled));
			}
		};

		struct OSInterface001 final : IOSInterface001
		{
			uint32_t GetBuildNumber() override { return OSBuildNumber; }

			void* GetService(const char* a_name, uint32_t a_revision) override
			{
				static WindService001 wind;
				static ActionsService001 actions;
				const auto name = Name(a_name);
				if (name == WindServiceName && a_revision == WindServiceRevision001)
					return static_cast<IOSWindService001*>(&wind);
				if (name == ActionsServiceName && a_revision == ActionsServiceRevision001)
					return static_cast<IOSActionsService001*>(&actions);
				return nullptr;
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
