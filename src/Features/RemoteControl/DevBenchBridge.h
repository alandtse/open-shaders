#pragma once

// Client-side bridge to the devbench host (https://github.com/alandtse/devbench).
// Registers Open Shaders' tools into devbench over its cross-plugin C-ABI so they are
// drivable from the shared bench (MCP + REST).
//
// The implementation compiles only with -DDEVBENCH_BRIDGE_ENABLED (set by CMake when the
// `devbench-api` port is available); otherwise this file compiles to an empty Install().
// When built in, Install() still fills the plugin API's tool table if no devbench host is
// present, so it is always safe to call.

#include <filesystem>
#include <optional>
#include <string>

namespace DevBenchBridge
{
	// Register our tools in the plugin API's tool table and, when present after kPostLoad,
	// in devbench. No-op if the bridge was built disabled. Safe to call always.
	void Install();

	/** @brief Publishes changed renderer notices at most once a second from Present. */
	void UpdateNotices();

	/** @brief One tool call devbench routed to Community Shaders. */
	struct Request
	{
		std::string tool;                     /**< @brief Registered tool name, e.g. communityshaders.feature. */
		std::filesystem::file_time_type time; /**< @brief When it arrived (file clock, for Util::FormatTimeAgo). */
	};

	/** @brief The most recent tool call; nothing before the first one or when the bridge is not built. Thread-safe. */
	std::optional<Request> GetLastRequest();
}
