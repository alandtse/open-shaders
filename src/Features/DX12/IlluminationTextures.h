#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string_view>
#include <vector>

namespace DX12
{
	/** @brief RGBA8 tile of sRGB color or linear RMAOS, with a linear RGB mean. */
	struct IlluminationTexture
	{
		static constexpr uint32_t kSide = 32;
		static constexpr uint32_t kMaxSide = 1024;
		static constexpr uint32_t kMaskSide = 256;
		static constexpr uint32_t kMaskCoarseSide = 16;
		std::array<uint32_t, kSide * kSide> pixels{};
		std::vector<uint32_t> detail;
		uint32_t side = kSide, mip = 0;
		float averageAlpha = 0;
		/** @brief Openness of a window mask, sharp and then coarse. Empty for other tiles. */
		std::vector<uint8_t> mask;
		float3 average{};
		bool valid = false;

		/** @brief Pack four RGBA8 alpha values in the byte order consumed by DXR any-hit. */
		[[nodiscard]] uint32_t AlphaWord(size_t word) const
		{
			const auto i = word * sizeof(uint32_t);
			return (pixels[i] >> 24u) | ((pixels[i + 1] >> 24u) << 8u) |
			       ((pixels[i + 2] >> 24u) << 16u) | (pixels[i + 3] & 0xff000000u);
		}
	};

	/** @brief Bounded asynchronous material source cache for Raytraced Illumination. */
	class IlluminationTextures
	{
	public:
		/** @brief Creates an empty cache. Jobs run on the DX12 scene decode lane. */
		IlluminationTextures();
		/** @brief Returns null while pending and an invalid tile for unavailable sources. */
		std::shared_ptr<const IlluminationTexture> Request(std::string_view path, uint32_t side = IlluminationTexture::kSide, bool priority = false);

	private:
		struct State;
		std::shared_ptr<State> state;
	};
}
