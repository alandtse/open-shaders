#pragma once

#include "IlluminationCrop.h"
#include "IlluminationTextures.h"

#include <DirectXPackedVector.h>
#include <DirectXTex.h>
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <d3d11.h>
#include <span>
#include <vector>

namespace DX12
{
	/** @brief DDS layouts with supported RGB and alpha channel semantics. */
	inline bool IlluminationDiffuseFormat(DXGI_FORMAT format, bool linear = false)
	{
		switch (DirectX::MakeLinear(format)) {
		case DXGI_FORMAT_BC4_UNORM:
		case DXGI_FORMAT_BC5_UNORM:
		case DXGI_FORMAT_BC5_SNORM:
		case DXGI_FORMAT_R8_UNORM:
		case DXGI_FORMAT_R8G8_UNORM:
		case DXGI_FORMAT_R16_UNORM:
			return linear;
		case DXGI_FORMAT_BC1_UNORM:
		case DXGI_FORMAT_BC2_UNORM:
		case DXGI_FORMAT_BC3_UNORM:
		case DXGI_FORMAT_BC7_UNORM:
		case DXGI_FORMAT_R8G8B8A8_UNORM:
		case DXGI_FORMAT_B8G8R8A8_UNORM:
		case DXGI_FORMAT_B8G8R8X8_UNORM:
			return true;
		default:
			return false;
		}
	}

	/** @brief Decode the supported DDS layouts into unorm RGBA values. */
	inline bool DecodeIlluminationRGBA(DirectX::Image& image, DirectX::ScratchImage& converted)
	{
		using namespace DirectX;
		constexpr auto kRGBA = DXGI_FORMAT_R8G8B8A8_UNORM;
		if (image.format == kRGBA)
			return true;
		const HRESULT hr = IsCompressed(image.format) ?
		                       Decompress(image, image.format == DXGI_FORMAT_BC5_SNORM ? DXGI_FORMAT_R8G8B8A8_SNORM : kRGBA, converted) :
		                       Convert(image, kRGBA, TEX_FILTER_FORCE_NON_WIC, TEX_THRESHOLD_DEFAULT, converted);
		if (FAILED(hr) || !converted.GetImage(0, 0, 0))
			return false;
		image = *converted.GetImage(0, 0, 0);
		return true;
	}

	/** @brief Detect a packed grass normal map from the lower-left texel of mip zero. */
	template <class ReadAt>
	bool DetectGrassAtlas(const DirectX::Image& source, size_t offset, ReadAt& read, IlluminationCrop& crop)
	{
		using namespace DirectX;
		constexpr size_t kBlockExtent = 4;
		constexpr size_t kMaxBlockBytes = 16;
		std::array<uint8_t, kMaxBlockBytes> data{};
		const size_t side = IsCompressed(source.format) ? kBlockExtent : 1;
		Image sample{ side, side, source.format, 0, 0, data.data() };
		if (FAILED(ComputePitch(sample.format, side, side, sample.rowPitch, sample.slicePitch)) ||
			sample.slicePitch > data.size() || sample.slicePitch > source.rowPitch ||
			!read(offset + source.slicePitch - source.rowPitch, std::span(data).first(sample.slicePitch)))
			return false;
		ScratchImage converted;
		if (!DecodeIlluminationRGBA(sample, converted))
			return false;
		PackedVector::XMUBYTEN4 rgba;
		std::memcpy(&rgba, sample.pixels + ((source.height - 1) % side) * sample.rowPitch, sizeof(rgba));
		const auto normal = XMVectorSubtract(XMVectorScale(PackedVector::XMLoadUByteN4(&rgba), 2.f), XMVectorSplatOne());
		if (XMVectorGetZ(normal) > 0.f && std::abs(XMVectorGetX(XMVector3Length(normal)) - 1.f) < crop.grassThreshold)
			crop.bounds[3] = 1u << 15;
		return true;
	}

	/** @brief Appends the average of each block of a square window mask and returns the average of all of it. */
	inline float AppendCoarseMask(std::vector<uint8_t>& mask)
	{
		constexpr size_t side = IlluminationTexture::kMaskSide, coarse = IlluminationTexture::kMaskCoarseSide;
		constexpr size_t block = side / coarse;
		std::array<uint32_t, coarse * coarse> sums{};
		uint64_t total = 0;
		for (size_t i = 0; i < side * side; ++i) {
			sums[i / side / block * coarse + i % side / block] += mask[i];
			total += mask[i];
		}
		for (const auto sum : sums)
			mask.push_back(uint8_t((sum + block * block / 2) / (block * block)));
		return float(total) / float(side * side * UINT8_MAX);
	}

	/** @brief Reads the nearest small DDS mip, sampling a bounded set of rows if the chain ends early. */
	template <class ReadAt>
	bool ReadIlluminationMip(size_t length, ReadAt read, IlluminationTexture& result, IlluminationCrop crop = {},
		uint32_t requested = IlluminationTexture::kSide)
	{
		using namespace DirectX;
		if (!std::has_single_bit(requested) || requested < IlluminationTexture::kSide || requested > IlluminationTexture::kMaxSide)
			return false;
		size_t side = crop.mask ? IlluminationTexture::kMaskSide : requested;
		constexpr size_t kBlockHeight = 4;
		constexpr auto kFlags = DDS_FLAGS_NO_LEGACY_EXPANSION;
		result.valid = false;
		constexpr size_t kDDSHeader = 4 + 124;
		constexpr size_t kDX10Extension = 20;
		std::array<uint8_t, kDDSHeader + kDX10Extension> header{};
		size_t offset = kDDSHeader;
		if (length < offset || !read(0, std::span(header).first(offset)))
			return false;
		TexMetadata meta{};
		if (FAILED(GetMetadataFromDDSMemory(header.data(), offset, kFlags, meta))) {
			if (length < header.size() || !read(offset, std::span(header).subspan(offset)) ||
				FAILED(GetMetadataFromDDSMemory(header.data(), header.size(), kFlags, meta)))
				return false;
			offset = header.size();
		}
		if (meta.dimension != TEX_DIMENSION_TEXTURE2D || meta.IsCubemap() || meta.arraySize != 1 ||
			!meta.width || !meta.height || !meta.mipLevels ||
			meta.width > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION || meta.height > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
			meta.mipLevels > D3D11_REQ_MIP_LEVELS || !IlluminationDiffuseFormat(meta.format, crop.Linear()))
			return false;

		Image source{ meta.width, meta.height, MakeLinear(meta.format), 0, 0, nullptr };
		const bool signedNormal = source.format == DXGI_FORMAT_BC5_SNORM;
		if (signedNormal && !crop.normal)
			return false;
		const bool twoChannel = crop.normal && (signedNormal || source.format == DXGI_FORMAT_BC5_UNORM || source.format == DXGI_FORMAT_R8G8_UNORM);
		for (size_t mip = 0; mip < meta.mipLevels; ++mip) {
			if (FAILED(ComputePitch(source.format, source.width, source.height, source.rowPitch, source.slicePitch)) ||
				source.slicePitch > length - offset)
				return false;
			if (mip == 0 && crop.grassThreshold > 0 && !DetectGrassAtlas(source, offset, read, crop))
				return false;
			const auto w = crop.Edge(2, source.width) - crop.Edge(0, source.width);
			const auto h = crop.Edge(3, source.height) - crop.Edge(1, source.height);
			// The bars of a narrow window need every texel, so its short edge decides.
			if (mip + 1 == meta.mipLevels || (crop.mask ? std::min(w, h) : std::max(w, h)) < side * 2) {
				if (!crop.mask)
					side = std::clamp(std::bit_floor(std::max(w, h)), size_t(IlluminationTexture::kSide), side);
				result.mip = uint32_t(mip);
				break;
			}
			offset += source.slicePitch;
			source.width = std::max(size_t{ 1 }, source.width / 2);
			source.height = std::max(size_t{ 1 }, source.height / 2);
		}

		const auto sample = [side](size_t pixel, size_t extent) { return (2 * pixel + 1) * extent / (2 * side); };
		const size_t block = IsCompressed(source.format) ? kBlockHeight : 1;
		const size_t top = crop.Edge(1, source.height), left = crop.Edge(0, source.width);
		const size_t height = crop.Edge(3, source.height) - top;
		const size_t width = crop.Edge(2, source.width) - left;
		if (!width || !height)
			return false;
		offset += top / block * source.rowPitch;
		const size_t firstRow = top % block;
		source.height = firstRow + height;
		source.slicePitch = (source.height + block - 1) / block * source.rowPitch;
		const bool sparse = height > side * block;
		if (sparse) {
			source.height = side * block;
			source.slicePitch = side * source.rowPitch;
		}
		// Single-level or malformed ultrawide sources must not expand into an unbounded RGBA allocation.
		constexpr size_t kMaxDecodedPixels = 16 * 1024 * 1024;
		if (source.width * source.height > kMaxDecodedPixels)
			return false;
		std::vector<uint8_t> data(source.slicePitch);
		if (sparse) {
			for (size_t y = 0; y < side; ++y)
				if (!read(offset + (firstRow + sample(y, height)) / block * source.rowPitch,
						std::span(data).subspan(y * source.rowPitch, source.rowPitch)))
					return false;
		} else if (!read(offset, std::span(data))) {
			return false;
		}
		source.pixels = data.data();
		ScratchImage converted;
		if (!DecodeIlluminationRGBA(source, converted))
			return false;

		result.side = uint32_t(side);
		result.detail.clear();
		if (!crop.mask && side > IlluminationTexture::kSide)
			result.detail.resize(side * side);
		auto* pixels = result.detail.empty() ? result.pixels.data() : result.detail.data();
		uint64_t alpha = 0;
		float totalWeight = 0;
		XMVECTOR total = XMVectorZero();
		result.mask.clear();
		for (size_t y = 0; y < side; ++y) {
			const auto sy = firstRow + sample(y, height);
			const auto* row = source.pixels + (sparse ? y * block + sy % block : sy) * source.rowPitch;
			for (size_t x = 0; x < side; ++x) {
				PackedVector::XMUBYTEN4 rgba;
				std::memcpy(&rgba, row + (left + sample(x, width)) * sizeof(rgba), sizeof(rgba));
				if (crop.mask) {
					result.mask.push_back(uint8_t(UINT8_MAX - rgba.w));
					continue;
				}
				if (twoChannel) {
					const auto decode = [signedNormal](uint8_t channel) {
						return signedNormal ? std::max(-1.f, float(std::bit_cast<int8_t>(channel)) / float(INT8_MAX)) :
						                      2.f * float(channel) / float(UINT8_MAX) - 1.f;
					};
					const float nx = decode(rgba.x), ny = decode(rgba.y);
					const float nz = std::sqrt(std::max(0.f, 1.f - nx * nx - ny * ny));
					PackedVector::XMStoreUByteN4(&rgba, XMVectorSet(nx * .5f + .5f, ny * .5f + .5f, nz * .5f + .5f, 1.f));
				}
				pixels[y * side + x] = rgba.v;
				alpha += rgba.w;
				const auto color = PackedVector::XMLoadUByteN4(&rgba);
				const float weight = crop.alphaWeighted ? XMVectorGetW(color) : 1.f;
				totalWeight += weight;
				total = XMVectorAdd(total, XMVectorScale(crop.Linear() ? color : XMColorSRGBToRGB(color), weight));
			}
		}
		if (crop.mask) {
			result.averageAlpha = 1.f;
			const float open = AppendCoarseMask(result.mask);
			result.average = { open, open, open };
			result.valid = true;
			return true;
		}
		result.averageAlpha = float(alpha) / float(side * side * UINT8_MAX);
		XMStoreFloat3(&result.average, totalWeight > 0 ? XMVectorScale(total, 1.f / totalWeight) : XMVectorZero());
		result.valid = true;
		return true;
	}
}
