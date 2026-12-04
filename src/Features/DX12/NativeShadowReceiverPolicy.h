#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <span>
#include <vector>
#include <unordered_map>

namespace DX12Native::ReceiverGeometry
{
	inline constexpr uint32_t kInvalid = UINT32_MAX;
	inline constexpr uint32_t kOpaque = 1u, kAlphaTest = 2u, kVertexAlpha = 4u,
		kClampU = 8u, kClampV = 16u, kReceiver = 32u, kCaster = 64u,
		kSkinned = 128u, kFirstPerson = 256u;
	inline constexpr uint32_t kReceiverMask = 1u, kCasterMask = 2u;

	enum class MaterialKind : uint32_t { Unsupported, Opaque, AlphaTest };

	struct Material
	{
		MaterialKind kind = MaterialKind::Unsupported;
		bool vertexAlpha = false, clampU = false, clampV = false;
		std::array<float, 4> uvTransform{ 1.0f, 1.0f, 0.0f, 0.0f };
		float alpha = 1.0f, threshold = 0.0f;
		uint32_t compare = 0;
	};

	struct AlphaImage
	{
		uint32_t width = 0, height = 0;
		std::span<const uint8_t> texels;
	};

	struct Vertex
	{
		std::array<float, 3> position{};
		std::array<float, 2> uv{};
		float alpha = 1.0f;
	};

	// Five 16-byte rows. InstanceID is an index into this immutable table,
	// not a stable identity; stable shape identity is stored separately.
	struct Record
	{
		uint32_t vertexOffset = 0, indexOffset = 0, indexCount = 0, vertexCount = 0;
		uint32_t identityLow = 0, identityHigh = 0, room = kInvalid, flags = 0;
		uint32_t alphaWordOffset = 0, alphaWidth = 0, alphaHeight = 0, alphaCompare = 0;
		std::array<float, 4> uvTransform{};
		float materialAlpha = 1.0f, alphaThreshold = 0.0f;
		uint32_t roomHigh = 0, skinnedPositionOffset = 0;
	};
	static_assert(sizeof(Record) == 80);
	static_assert(sizeof(Vertex) == 24);

	inline bool AlphaPass(float value, float threshold, uint32_t compare)
	{
		switch (compare) {
		case 0: return true;
		case 1: return value < threshold;
		case 2: return value == threshold;
		case 3: return value <= threshold;
		case 4: return value > threshold;
		case 5: return value != threshold;
		case 6: return value >= threshold;
		default: return false;
		}
	}

	inline bool ValidAlphaImage(const AlphaImage& image)
	{
		return image.width && image.height && image.width <= 16384u && image.height <= 16384u &&
		       uint64_t(image.width) * image.height == image.texels.size() &&
		       image.texels.size() <= UINT32_MAX;
	}

	// Prepared CPU contract for native geometry publication. Keep the vertex
	// position and UV/opacity streams separate so a skinned producer can
	// replace positions without copying immutable texture attributes.
	struct Table
	{
		std::vector<Record> records;
		std::vector<std::array<float, 3>> positions, attributes;
		std::vector<uint32_t> indices, alphaWords;
		std::unordered_map<uintptr_t, uint32_t> alphaOffsets;

		bool Append(uint64_t identity, uint32_t room, std::span<const Vertex> vertices,
			std::span<const uint32_t> triangles, const Material& material, const AlphaImage& opacity,
			bool receiver = true, bool caster = true, uintptr_t alphaIdentity = 0)
		{
			if (!identity || (!receiver && !caster) || vertices.empty() || triangles.empty() ||
				triangles.size() % 3 || records.size() >= (1u << 24u) ||
				vertices.size() > UINT32_MAX - positions.size() ||
				triangles.size() > UINT32_MAX - indices.size() ||
				(material.kind != MaterialKind::Opaque && material.kind != MaterialKind::AlphaTest))
				return false;
			const bool alphaTest = material.kind == MaterialKind::AlphaTest;
			if (alphaTest && (!ValidAlphaImage(opacity) || material.compare > 7 ||
				!std::isfinite(material.alpha) || !std::isfinite(material.threshold) ||
				material.alpha < 0.0f || material.alpha > 1.0f ||
				material.threshold < 0.0f || material.threshold > 1.0f ||
				!std::ranges::all_of(material.uvTransform, [](float x) { return std::isfinite(x); })))
				return false;
			for (const auto& v : vertices) {
				if (!std::ranges::all_of(v.position, [](float x) { return std::isfinite(x); }))
					return false;
				if (alphaTest && (!std::ranges::all_of(v.uv, [](float x) { return std::isfinite(x); }) ||
					(material.vertexAlpha && (!std::isfinite(v.alpha) || v.alpha < 0.0f || v.alpha > 1.0f))))
					return false;
			}
			if (!std::ranges::all_of(triangles, [&](uint32_t i) { return i < vertices.size(); }))
				return false;
			const auto retained = alphaIdentity ? alphaOffsets.find(alphaIdentity) : alphaOffsets.end();
			const size_t words = alphaTest && retained == alphaOffsets.end() ? (opacity.texels.size() + 3ull) / 4ull : 0;
			if (words > UINT32_MAX - alphaWords.size())
				return false;

			Record record{};
			record.vertexOffset = uint32_t(positions.size());
			record.vertexCount = uint32_t(vertices.size());
			record.indexOffset = uint32_t(indices.size());
			record.indexCount = uint32_t(triangles.size());
			record.identityLow = uint32_t(identity);
			record.identityHigh = uint32_t(identity >> 32);
			record.room = room;
			record.flags = (alphaTest ? kAlphaTest : kOpaque) | (receiver ? kReceiver : 0u) | (caster ? kCaster : 0u);
			if (alphaTest) {
				record.flags |= (material.vertexAlpha ? kVertexAlpha : 0u) |
					(material.clampU ? kClampU : 0u) | (material.clampV ? kClampV : 0u);
				record.alphaWordOffset = retained == alphaOffsets.end() ? uint32_t(alphaWords.size()) : retained->second;
				record.alphaWidth = opacity.width;
				record.alphaHeight = opacity.height;
				record.alphaCompare = material.compare;
				record.uvTransform = material.uvTransform;
				record.materialAlpha = material.alpha;
				record.alphaThreshold = material.threshold;
				if (words) {
					alphaWords.resize(alphaWords.size() + words, 0u);
					for (size_t i = 0; i < opacity.texels.size(); ++i)
						alphaWords[record.alphaWordOffset + i / 4] |= uint32_t(opacity.texels[i]) << (8u * (i & 3u));
					if (alphaIdentity)
						alphaOffsets.emplace(alphaIdentity, record.alphaWordOffset);
				}
			}
			for (const auto& v : vertices) {
				positions.push_back(v.position);
				attributes.push_back(alphaTest ? std::array<float, 3>{ v.uv[0], v.uv[1], material.vertexAlpha ? v.alpha : 1.0f } :
					std::array<float, 3>{ 0.0f, 0.0f, 1.0f });
			}
			indices.insert(indices.end(), triangles.begin(), triangles.end());
			records.push_back(record);
			return true;
		}
	};
}
