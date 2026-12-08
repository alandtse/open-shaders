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

	/** @brief Receives a JSON result; the string is valid only for the duration of the call. */
	using WriteFn = void (*)(void* a_sink, const char* a_resultJson);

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

	/** @brief Open Shaders' plugin API: versioned typed services plus every DevBench tool. */
	struct IOSInterface001
	{
		/** @brief Build of the OSAP provider; independent of the CSAP build number. */
		virtual uint32_t GetBuildNumber() = 0;

		/** @return The named service at that revision, or nullptr when it is not provided. */
		virtual void* GetService(const char* a_name, uint32_t a_revision) = 0;

		/** @brief Writes, exactly once, a JSON array of {name, descriptor} sorted by name. */
		virtual void ListTools(void* a_sink, WriteFn a_write) = 0;

		/** @brief Runs a tool with a JSON-object argument string; false, with no write, when the name is unknown. */
		virtual bool CallTool(const char* a_name, const char* a_argsJson, void* a_sink, WriteFn a_write) = 0;
	};

	/** @brief Consumer helper: call after kPostLoad; nullptr when Open Shaders is absent or refuses the revision. */
	IOSInterface001* GetOSInterface001();
}
