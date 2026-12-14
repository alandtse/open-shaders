#include "NifPath.h"

#include "Utils/StringUtils.h"

namespace ScreenSpacePhysicalParticles::NifPath
{
	std::string Normalize(std::string_view a_modelPath)
	{
		a_modelPath = Util::TrimAscii(a_modelPath);
		if (a_modelPath.size() >= 2 &&
			((a_modelPath.front() == '"' && a_modelPath.back() == '"') ||
				(a_modelPath.front() == '\'' && a_modelPath.back() == '\''))) {
			a_modelPath.remove_prefix(1);
			a_modelPath.remove_suffix(1);
		}

		return Util::NormalizeMeshPath(a_modelPath).substr(Util::kMeshFolder.size() + 1);
	}

	std::string_view Filename(std::string_view a_normalizedPath) noexcept
	{
		const auto separator = a_normalizedPath.find_last_of('\\');
		return separator == std::string_view::npos ? a_normalizedPath : a_normalizedPath.substr(separator + 1);
	}

	bool IsValid(std::string_view a_normalizedPath)
	{
		return Util::IsValidMeshPath(std::string(Util::kMeshFolder) + '\\' + std::string(a_normalizedPath));
	}
}
