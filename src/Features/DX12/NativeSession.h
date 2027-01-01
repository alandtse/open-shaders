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
	[[nodiscard]] bool RendererAvailable() noexcept;
	[[nodiscard]] bool OwnsPresentation(void* host) noexcept;
	[[nodiscard]] bool SupplyMenu(void* swap, void* context, void* host) noexcept;
	void StartViewer() noexcept;
	void IndexMaterials() noexcept;
	void RecordNativeTexture(const char* path) noexcept;
	void IndexNativeTexture(const char* path, bool available) noexcept;
	void EnableTextureLoading() noexcept;
	[[nodiscard]] bool EarlyTextures() noexcept;
	[[nodiscard]] bool AttachTextureHook(void** original, void* hook) noexcept;
}
