#pragma once

#include <atomic>
#include <cstdint>

namespace OSNative
{
	// DataLoaded can run on a loader thread while other plugins still initialize graphics.
	class ViewerStartup
	{
		enum class Phase : std::uint8_t { Waiting, Armed, Queued, Started };
		std::atomic<Phase> phase{ Phase::Waiting };

	public:
		void Arm() noexcept
		{
			auto expected = Phase::Waiting;
			phase.compare_exchange_strong(expected, Phase::Armed);
		}

		[[nodiscard]] bool TryQueue() noexcept
		{
			auto expected = Phase::Armed;
			return phase.load(std::memory_order_relaxed) == expected &&
			       phase.compare_exchange_strong(expected, Phase::Queued);
		}

		void Retry() noexcept
		{
			auto expected = Phase::Queued;
			phase.compare_exchange_strong(expected, Phase::Armed);
		}

		[[nodiscard]] bool Begin(bool mainMenu, bool loadingOrPlaying) noexcept
		{
			if (!mainMenu && !loadingOrPlaying) {
				Retry();
				return false;
			}
			auto expected = Phase::Queued;
			return phase.compare_exchange_strong(expected, Phase::Started);
		}
	};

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
