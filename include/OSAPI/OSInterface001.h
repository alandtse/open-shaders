// SPDX-License-Identifier: LGPL-3.0-or-later
// See COPYING.LESSER and API.md ("Consumer licensing").

#pragma once

#include "VRAPI/OSWindTypes.h"

#include <cstdint>

namespace OSPluginAPI
{
	inline constexpr const char* OSPluginName = "CommunityShaders";
	inline constexpr uint32_t OSInterfaceRevision001 = 1;
	inline constexpr uint32_t OSInterfaceRevision = OSInterfaceRevision001;

	/** @brief Interface request dispatched to OSPluginName; the provider fills GetApiFunction. */
	struct OSMessage
	{
		enum : uint32_t
		{
			kMessage_GetInterface = 0x4F534150  // "OSAP"
		};
		uint32_t structSize = sizeof(OSMessage);
		uint32_t messageVersion = 1;
		void* (*GetApiFunction)(uint32_t a_revision) = nullptr;
	};

	inline constexpr const char* WindServiceName = "os.wind";
	inline constexpr uint32_t WindServiceRevision001 = 1;

	/** @brief "os.wind" revision 1: batched sampling from one published wind frame. */
	struct IOSWindService001
	{
		/** @brief Samples full visual wind for at most CSWindMaximumBatchSize finite positions. */
		virtual bool SampleWind(const CSPluginAPI::WindVector* a_positions, CSPluginAPI::WindSample* a_samples, uint32_t a_count) = 0;

		/** @brief Samples full wind and wind excluding transients whose game event already applies a force. */
		virtual bool SampleWindExcludingHavokImpulses(const CSPluginAPI::WindVector* a_positions, CSPluginAPI::WindSampleWithHavokExclusion* a_samples, uint32_t a_count) = 0;
	};

	inline constexpr const char* ActionsServiceName = "os.actions";
	inline constexpr uint32_t ActionsServiceRevision001 = 1;

	/** @brief State published once per frame for an action. */
	enum class ActionState : uint32_t
	{
		kUnavailable = 0,
		kInactive = 1,
		kActive = 2,
	};

	/** @brief Outcome of an actions call or queued request. */
	enum class ActionResult : uint32_t
	{
		kOk = 0,
		kPending = 1,  ///< Queued; poll the ticket.
		kUnknownId = 2,
		kUnavailable = 3,  ///< The action exists but cannot change now (feature off, first-time setup, before the first frame).
		kQueueFull = 4,
		kInvalidArgs = 5,
		kExpired = 6,  ///< The result was dropped; poll within a few seconds of the request.
		kFailed = 7,
	};

	/**
	 * @brief "os.actions" revision 1: menus, editors and toggles other plugins may open, close or watch,
	 * and hotkeys they may suppress, addressed by stable string ids (see API.md).
	 *
	 * Every method is safe from any thread and never waits for a frame: states come from the last
	 * frame's snapshot and requests apply on the render thread at the next frame.
	 */
	struct IOSActionsService001
	{
		virtual uint32_t GetActionCount() = 0;
		/** @return The id at a_index, valid for the process lifetime, or nullptr past the end. */
		virtual const char* GetActionId(uint32_t a_index) = 0;
		virtual ActionState GetActionState(const char* a_id) = 0;
		/** @brief Increments whenever any published action state changes. */
		virtual uint64_t GetStateGeneration() = 0;
		/** @brief Queues opening or closing an action; kPending sets o_ticket. */
		virtual ActionResult RequestActionActive(const char* a_id, bool a_active, uint64_t* o_ticket) = 0;
		/** @return kPending until the request is applied, then its result. */
		virtual ActionResult PollRequest(uint64_t a_ticket) = 0;

		virtual uint32_t GetHotkeyCount() = 0;
		/** @return The hotkey id at a_index, valid for the process lifetime, or nullptr past the end. */
		virtual const char* GetHotkeyId(uint32_t a_index) = 0;
		/** @return False while any plugin has the hotkey disabled. */
		virtual bool IsHotkeyEnabled(const char* a_id) = 0;
		/** @brief Sets this plugin's own mask without touching the player's binding; a hotkey runs only when no plugin disables it. */
		virtual ActionResult SetHotkeyEnabled(const char* a_pluginName, const char* a_id, bool a_enabled) = 0;
	};

	/** @brief Open Shaders' plugin API: versioned typed services. */
	struct IOSInterface001
	{
		/** @brief Build of the OSAP provider; independent of the CSAP build number. */
		virtual uint32_t GetBuildNumber() = 0;

		/** @return The named service at that revision, or nullptr when it is not provided. */
		virtual void* GetService(const char* a_name, uint32_t a_revision) = 0;
	};

	/** @brief Consumer helper: call at or after kPostPostLoad; nullptr when Open Shaders is absent or refuses the revision. */
	IOSInterface001* GetOSInterface001();
}
