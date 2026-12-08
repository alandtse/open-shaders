// SPDX-License-Identifier: LGPL-3.0-or-later
// See COPYING.LESSER and API.md ("Consumer licensing").

#include "OSAPI/OSInterface001.h"

#include <SKSE/SKSE.h>

OSPluginAPI::IOSInterface001* OSPluginAPI::GetOSInterface001()
{
	static IOSInterface001* cached = nullptr;
	if (cached)
		return cached;

	const auto messaging = SKSE::GetMessagingInterface();
	if (!messaging)
		return nullptr;

	OSMessage message;
	if (!messaging->Dispatch(OSMessage::kMessage_GetInterface, &message, sizeof(OSMessage), OSPluginName) || !message.GetApiFunction)
		return nullptr;

	cached = static_cast<IOSInterface001*>(message.GetApiFunction(OSInterfaceRevision));
	return cached;
}
