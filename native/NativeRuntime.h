#pragma once

#include <cstdint>

namespace OSNative
{
	using TextureAtFn = const char* (*)(std::uint32_t) noexcept;

	// Only POD and borrowed, immutable UTF strings cross the module boundary.
	// Run blocks its private worker. No renderer object crosses into SKSE.
	struct RuntimeConfig
	{
		std::uint32_t width, height, generation;
		const wchar_t* settings;
		const wchar_t* dataRoot;
		TextureAtFn textureAt;
		void (*resident)(const char* path) noexcept;
		void (*candidate)(const char* path, bool available) noexcept;
		void (*assetsReady)() noexcept;
		TextureAtFn pluginAt;
		bool (*readAsset)(const char* path, void* context, std::uint32_t* length,
			void* (*reserve)(void*, std::uint32_t) noexcept) noexcept;
		void (*presented)(void* host, void* output) noexcept;
		void (*retire)() noexcept;
		void (*startup)(const char* stage) noexcept;
	};

	struct RuntimeAPI
	{
		std::uint32_t size;
		std::uint32_t configSize;
		const wchar_t* bundle;
		int (*run)(const RuntimeConfig&) noexcept;
		bool (*supplyMenu)(void* swap, void* context, void* host) noexcept;
	};
	using QueryRuntime = const RuntimeAPI* (*)() noexcept;
}
