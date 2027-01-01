#pragma once

#include <array>
#include <string>

namespace OSNative
{
	struct AuthoredSet
	{
		std::string editor;
		std::array<std::string, 8> paths;
	};

	[[nodiscard]] const AuthoredSet* FindMaterial(const char* diffuse, const char* normal, const char* response, bool terrain);
}
