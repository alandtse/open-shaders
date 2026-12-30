#pragma once

#include <string>

namespace DX12
{
	/** @brief Install the lightweight NIF reader only for an active Illumination session. */
	void InstallIlluminationMaterials();

	/** @brief Resolve land texture sets once after plugins load, without retaining engine textures. */
	void IndexIlluminationLandMaterials();
	[[nodiscard]] std::string IlluminationLandResponse(const std::string& diffuse);
}
