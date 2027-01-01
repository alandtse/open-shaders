#pragma once

#include <array>
#include <cstdint>
#include <string>

namespace OSNative
{
	struct AuthoredSet
	{
		std::string editor;
		std::array<std::string, 8> paths;
	};

	[[nodiscard]] const AuthoredSet* FindMaterial(const char* diffuse, const char* normal, const char* response, bool terrain);
	// Published once before the rendering worker starts. No engine objects escape.
	[[nodiscard]] const char* TextureAt(uint32_t index) noexcept;
	[[nodiscard]] const char* PluginAt(uint32_t index) noexcept;
	[[nodiscard]] bool ReadAsset(const char* path, void* context, uint32_t* length,
		void* (*reserve)(void*, uint32_t) noexcept) noexcept;
}
