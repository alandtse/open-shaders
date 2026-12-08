// SPDX-License-Identifier: LGPL-3.0-or-later
// See COPYING.LESSER and API.md ("Consumer licensing").

#include "OSAPI/OSInterface001.h"

#include <SKSE/SKSE.h>

#include <atomic>

OSPluginAPI::IOSInterface001* OSPluginAPI::GetOSInterface001()
{
	static std::atomic<IOSInterface001*> cached{ nullptr };
	if (auto* interface001 = cached.load(std::memory_order_acquire))
		return interface001;

	const auto messaging = SKSE::GetMessagingInterface();
	if (!messaging)
		return nullptr;

	OSMessage message;
	if (!messaging->Dispatch(OSMessage::kMessage_GetInterface, &message, sizeof(OSMessage), OSPluginName) || !message.GetApiFunction)
		return nullptr;

	auto* interface001 = static_cast<IOSInterface001*>(message.GetApiFunction(OSInterfaceRevision));
	cached.store(interface001, std::memory_order_release);
	return interface001;
}
