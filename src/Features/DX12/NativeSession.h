#pragma once

namespace OSNative
{
	[[nodiscard]] bool Pending() noexcept;
	[[nodiscard]] bool QueueFailed() noexcept;
	[[nodiscard]] bool Queue(bool enable);
	[[nodiscard]] bool TryStart();
	[[nodiscard]] bool RegisterObserver();
	void StartViewer() noexcept;
	void IndexMaterials() noexcept;
}
