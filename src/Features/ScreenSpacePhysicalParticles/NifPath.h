#pragma once

#include <string>
#include <string_view>

// Normalized paths are lowercase, backslash-delimited, and relative to Data\Meshes.
namespace ScreenSpacePhysicalParticles::NifPath
{
	[[nodiscard]] std::string Normalize(std::string_view a_modelPath);

	[[nodiscard]] std::string_view Filename(std::string_view a_normalizedPath) noexcept;

	[[nodiscard]] bool IsValid(std::string_view a_normalizedPath);
}
