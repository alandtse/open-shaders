#include "Textures.h"

#include "../Editor/Files.h"
#include "Globals.h"
#include "LegacyTextures.h"

#include <DirectXTex.h>

namespace SkinTextures
{
	namespace
	{
		// Largest mip side that is still cheap to decode when classifying a texture.
		constexpr size_t ClassifySize = 128;
		// Bounds the rows decoded per texture, so one without a small mip stays cheap.
		constexpr size_t ClassifyStrips = 32;

		bool IsGrayscaleStrip(const DirectX::Image& a_strip)
		{
			const DirectX::Image* source = &a_strip;
			DirectX::ScratchImage converted;
			if (DirectX::IsCompressed(a_strip.format)) {
				if (FAILED(DirectX::Decompress(a_strip, DXGI_FORMAT_R8G8B8A8_UNORM, converted)))
					return false;
				source = converted.GetImage(0, 0, 0);
			} else if (a_strip.format != DXGI_FORMAT_R8G8B8A8_UNORM) {
				if (FAILED(DirectX::Convert(a_strip, DXGI_FORMAT_R8G8B8A8_UNORM, DirectX::TEX_FILTER_DEFAULT, DirectX::TEX_THRESHOLD_DEFAULT, converted)))
					return false;
				source = converted.GetImage(0, 0, 0);
			}
			for (size_t y = 0; y < source->height; ++y) {
				const auto* pixel = source->pixels + y * source->rowPitch;
				for (size_t x = 0; x < source->width; ++x, pixel += 4) {
					// The same test Lighting.hlsl applies per pixel to legacy wet maps.
					const bool redOnly = pixel[1] == 0 && pixel[2] == 0;
					const auto [low, high] = std::minmax({ pixel[0], pixel[1], pixel[2] });
					const bool gray = high - low <= SkinLegacy::GrayscaleMaxSpread && pixel[3] >= SkinLegacy::GrayscaleMinAlpha;
					if (!redOnly && !gray)
						return false;
				}
			}
			return true;
		}

		bool IsGrayscale(const DirectX::ScratchImage& a_image)
		{
			const auto& metadata = a_image.GetMetadata();
			size_t mip = 0;
			while (mip + 1 < metadata.mipLevels && std::max(metadata.width >> mip, metadata.height >> mip) > ClassifySize)
				++mip;
			const auto& source = *a_image.GetImage(mip, 0, 0);
			const size_t stripHeight = DirectX::IsCompressed(metadata.format) ? 4 : 1;
			const size_t strips = (source.height + stripHeight - 1) / stripHeight;
			const size_t step = std::max<size_t>(1, (strips + ClassifyStrips - 1) / ClassifyStrips);
			for (size_t i = 0; i < strips; i += step) {
				auto strip = source;
				strip.height = std::min(stripHeight, source.height - i * stripHeight);
				strip.pixels = source.pixels + i * source.rowPitch;
				strip.slicePitch = source.rowPitch;
				if (!IsGrayscaleStrip(strip))
					return false;
			}
			return true;
		}

		bool IsPlaceholder(const DirectX::TexMetadata& a_metadata)
		{
			return a_metadata.width <= SkinLegacy::PlaceholderSize || a_metadata.height <= SkinLegacy::PlaceholderSize;
		}

		/// Formats a material may name; auto-found files accept a few older ones too.
		bool IsNamedFormat(DXGI_FORMAT a_format)
		{
			switch (DirectX::MakeLinear(a_format)) {
			case DXGI_FORMAT_R8G8B8A8_UNORM:
			case DXGI_FORMAT_B8G8R8A8_UNORM:
			case DXGI_FORMAT_BC1_UNORM:
			case DXGI_FORMAT_BC2_UNORM:
			case DXGI_FORMAT_BC3_UNORM:
			case DXGI_FORMAT_BC5_UNORM:
			case DXGI_FORMAT_BC7_UNORM:
				return true;
			default:
				return false;
			}
		}

		DirectX::TexMetadata Metadata(std::span<const uint8_t> a_bytes, bool a_legacy = false, bool a_singleChannel = false)
		{
			DirectX::TexMetadata metadata{};
			if (FAILED(DirectX::GetMetadataFromDDSMemory(a_bytes.data(), a_bytes.size(), DirectX::DDS_FLAGS_NONE, metadata)) ||
				metadata.dimension != DirectX::TEX_DIMENSION_TEXTURE2D || metadata.arraySize != 1 || metadata.IsCubemap() ||
				metadata.width > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION || metadata.height > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION)
				throw std::runtime_error(T("feature.skin.expected_a_single_2d_dds_texture", "Expected a single 2D DDS texture."));
			if (a_legacy && IsPlaceholder(metadata))
				return metadata;
			const auto format = DirectX::MakeLinear(metadata.format);
			const bool oldColor = a_legacy && format == DXGI_FORMAT_B8G8R8X8_UNORM;
			const bool oldGray = a_singleChannel && (format == DXGI_FORMAT_BC4_UNORM || format == DXGI_FORMAT_R8_UNORM);
			if (!IsNamedFormat(format) && !oldColor && !oldGray)
				throw std::runtime_error(T("feature.skin.dds_format", "Use RGBA8, BC1/2/3/7, or BC5 UNORM for detail normals without a mask."));
			return metadata;
		}
	}

	DXGI_FORMAT Validate(const std::string& a_path)
	{
		if (!a_path.empty()) {
			const auto bytes = SkinEditor::ReadResource(a_path);
			const auto metadata = Metadata(bytes);
			DirectX::ScratchImage image;
			if (FAILED(DirectX::LoadFromDDSMemory(bytes.data(), bytes.size(), DirectX::DDS_FLAGS_NONE, nullptr, image)))
				throw std::runtime_error(T("feature.skin.dds_decoding_failed", "DDS decoding failed."));
			return metadata.format;
		}
		return DXGI_FORMAT_UNKNOWN;
	}

	Resource Load(const std::string& a_path, bool a_legacy)
	{
		Resource result;
		if (a_path.empty())
			return result;
		try {
			const auto found = a_legacy ? SkinEditor::FindResource(a_path) : std::optional(SkinEditor::ReadResource(a_path));
			if (!found)
				return result;
			const auto& bytes = *found;
			const auto metadata = Metadata(bytes, a_legacy, a_legacy && a_path.ends_with(SkinLegacy::WetSuffix));
			if (a_legacy && IsPlaceholder(metadata))
				return result;
			DirectX::ScratchImage image;
			if (FAILED(DirectX::LoadFromDDSMemory(bytes.data(), bytes.size(), DirectX::DDS_FLAGS_NONE, nullptr, image)))
				throw std::runtime_error(T("feature.skin.dds_decoding_failed", "DDS decoding failed."));
			result.srgb = DirectX::MakeLinear(metadata.format) != metadata.format;
			image.OverrideFormat(DirectX::MakeLinear(metadata.format));
			if (FAILED(DirectX::CreateShaderResourceView(globals::d3d::device, image.GetImages(), image.GetImageCount(), image.GetMetadata(), result.view.put())))
				throw std::runtime_error(T("feature.skin.dds_resource_creation_failed", "DDS resource creation failed."));
			result.grayscale = IsGrayscale(image);
			result.legacyOnly = !IsNamedFormat(metadata.format);
			if (!a_legacy)
				result.fingerprint = SkinEditor::Fingerprint(bytes);
			result.reconstructNormal = metadata.format == DXGI_FORMAT_BC5_UNORM;
			if (metadata.format == DXGI_FORMAT_BC5_SNORM)
				throw std::runtime_error(T("feature.skin.use_unsigned_bc5_or_an_rgb_normal_texture", "Use unsigned BC5 or an RGB normal texture."));
		} catch (const std::exception& e) {
			result.view = nullptr;
			result.error = e.what();
			logger::warn("[Advanced Skin] {}: {}", a_path, result.error);
		}
		return result;
	}
}
