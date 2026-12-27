#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <string_view>

namespace DX12
{
	/** @brief Small sRGB RGBA8 reflection tile and its linear diffuse mean. */
	struct IlluminationTexture
	{
		static constexpr uint32_t kSide = 32;
		std::array<uint32_t, kSide * kSide> pixels{};
		float3 average{};
		bool valid = false;
	};

	/** @brief Bounded asynchronous diffuse source cache for Raytraced Illumination. */
	class IlluminationTextures
	{
	public:
		/** @brief Creates an empty cache. Jobs run on the DX12 scene decode lane. */
		IlluminationTextures();
		/** @brief Returns null while pending and an invalid tile for unavailable sources. */
		std::shared_ptr<const IlluminationTexture> Request(std::string_view path);

	private:
		struct State;
		std::shared_ptr<State> state;
	};
}
