#pragma once

#include "Utils/ContentHash.h"
#include <array>
#include <bit>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace DX12Native
{
	inline constexpr uint32_t kAlphaInstanceID = 0x00ffffffu;
	inline constexpr uint32_t AlphaInstanceID(uint32_t group) { return group == 2u ? kAlphaInstanceID : kAlphaInstanceID - 1u - group; }
	inline constexpr uint64_t kAlphaCacheBytes = 256ull * 1024u * 1024u;
	inline constexpr uint64_t kAlphaMaxAssetBytes = 64ull * 1024u * 1024u;
	struct AlphaVertex { float u, v, alpha; };
	static_assert(sizeof(AlphaVertex) == 12);
	struct AlphaVertexLayout
	{
		uint32_t stride = 0, uv = 0, color = 0;
		bool hasUV = false, hasColor = false;
	};
	struct AlphaMaterial
	{
		std::string path;
		float scaleU = 1, scaleV = 1, offsetU = 0, offsetV = 0;
		float materialAlpha = 1, threshold = 0;
		uint32_t comparison = 0, clampMode = 3;
	};
	struct AlphaImage
	{
		uint32_t width = 0, height = 0;
		std::vector<uint32_t> words;
		Util::ContentHash::Hash128 fingerprint;
	};
	struct AlphaGeometry
	{
		AlphaMaterial material;
		std::vector<AlphaVertex> vertices;
		std::shared_ptr<const AlphaImage> image;
		Util::ContentHash::Hash128 key;
		uint64_t ByteSize() const { return sizeof(AlphaGeometry) + material.path.size() + vertices.size() * sizeof(AlphaVertex); }
	};
	inline Util::ContentHash::Hash128 AlphaMaterialKey(const AlphaMaterial& material)
	{
		const std::array<uint32_t, 8> values{ std::bit_cast<uint32_t>(material.scaleU), std::bit_cast<uint32_t>(material.scaleV),
			std::bit_cast<uint32_t>(material.offsetU), std::bit_cast<uint32_t>(material.offsetV),
			std::bit_cast<uint32_t>(material.materialAlpha), std::bit_cast<uint32_t>(material.threshold),
			material.comparison, material.clampMode };
		return Util::ContentHash::CombineHashes(Util::ContentHash::HashString(material.path),
			Util::ContentHash::HashBytes(values.data(), sizeof(values)));
	}
	inline Util::ContentHash::Hash128 AlphaGeometryKey(const AlphaGeometry& geometry)
	{
		return Util::ContentHash::CombineHashes(AlphaMaterialKey(geometry.material),
			Util::ContentHash::CombineHashes(geometry.image->fingerprint,
				Util::ContentHash::HashBytes(geometry.vertices.data(), geometry.vertices.size() * sizeof(AlphaVertex))));
	}

	using AlphaTriangle = std::array<uint32_t, 16>;
	inline AlphaTriangle PackAlphaTriangle(const AlphaVertex& a, const AlphaVertex& b, const AlphaVertex& c,
		const AlphaMaterial& material, const AlphaImage& image, uint32_t wordOffset)
	{
		return { std::bit_cast<uint32_t>(a.u), std::bit_cast<uint32_t>(a.v),
			std::bit_cast<uint32_t>(b.u), std::bit_cast<uint32_t>(b.v),
			std::bit_cast<uint32_t>(c.u), std::bit_cast<uint32_t>(c.v),
			std::bit_cast<uint32_t>(a.alpha), std::bit_cast<uint32_t>(b.alpha), std::bit_cast<uint32_t>(c.alpha),
			std::bit_cast<uint32_t>(material.materialAlpha), std::bit_cast<uint32_t>(material.threshold),
			material.comparison, material.clampMode, wordOffset, image.width, image.height };
	}
	static_assert(sizeof(AlphaTriangle) == 64);
}
