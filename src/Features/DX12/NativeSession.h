#pragma once

#include <cstdint>

namespace OSNative
{
	[[nodiscard]] bool Pending() noexcept;
	[[nodiscard]] bool QueueFailed() noexcept;
	[[nodiscard]] bool Queue(bool enable);
	[[nodiscard]] bool TryStart();
	void ConfigureNativeLights(std::uint32_t unify, std::uint32_t exclude) noexcept;
	[[nodiscard]] bool RegisterObserver();
	void StartViewer() noexcept;
	void IndexMaterials() noexcept;
}
