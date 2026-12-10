#pragma once

#include "OSAPI/OSInterface001.h"

namespace OSPluginAPI
{
	/** @brief Build reported by IOSInterface001::GetBuildNumber(). */
	inline constexpr uint32_t OSBuildNumber = 1;

	/** @return The interface for revision 0 (latest) or 1, otherwise nullptr. */
	void* GetApi(uint32_t a_revision);

	/** @brief Answers OSAP interface requests from any plugin. */
	void ModMessageHandler(SKSE::MessagingInterface::Message* a_message);
}
