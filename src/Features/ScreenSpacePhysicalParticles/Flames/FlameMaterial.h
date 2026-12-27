#pragma once

#include "Features/ScreenSpacePhysicalParticles/Utils/SpriteStretch.h"

#include <cstdint>
#include <winrt/base.h>

namespace ScreenSpacePhysicalParticles
{
	/** @brief What the sprites of one flame particle system are drawn with, taken from the game's own material. */
	struct FlameMaterial
	{
		winrt::com_ptr<ID3D11ShaderResourceView> picture;
		winrt::com_ptr<ID3D11ShaderResourceView> palette;
		float4 tint{ 1, 1, 1, 1 };
		float colorScale{ 1.0F };
		float3 emittance{ 1, 1, 1 };   // light that the owner gives the sprites, such as that of a region
		float lightingInfluence{};     // share of the color that outdoor light changes, 0 to 1
		float softDepth{};             // zero when the sprites do not fade towards the scene
		std::uint32_t paletteFlags{};  // as Native::PaletteFlags
		bool usesParticleColor{};
		bool isAdditive{};  // the sprites only add light to the scene
		SpriteStretch stretch;

		/**
		 * @brief Reads the material of a system whose sprites are flames of a placed object or of a torch, carried ones included.
		 * @return False when it is anything else, when its sprites cannot be read, or while its textures load. Any thread.
		 */
		[[nodiscard]] static bool Read(const RE::NiParticleSystem& a_system, FlameMaterial& a_out);
	};
}
