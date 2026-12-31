#pragma once

#include "../../../package/Shaders/Common/IlluminationHit.hlsli"
#include "../../../package/Shaders/Common/IlluminationPhysical.hlsli"
#include "IlluminationMaterialPolicy.h"
#include "Utils/ContentHash.h"
#include <DirectXPackedVector.h>
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace DX12
{
	constexpr bool ValidPackedLandscapeWeights(const std::array<uint32_t, 2>& w)
	{
		const auto sum = (w[0] & 255u) + ((w[0] >> 8u) & 255u) + ((w[0] >> 16u) & 255u) +
		                 (w[0] >> 24u) + (w[1] & 255u) + ((w[1] >> 8u) & 255u);
		constexpr uint32_t kUnormOne = 255, kWeightTolerance = 15;
		return sum >= kUnormOne - kWeightTolerance && sum <= kUnormOne + kWeightTolerance;
	}

	/** @brief Packs UVs in the format consumed by both posed and rigid hit records. */
	[[nodiscard]] inline uint32_t PackHitUV(float2 uv)
	{
		using DirectX::PackedVector::XMConvertFloatToHalf;
		if (!std::isfinite(uv.x) || !std::isfinite(uv.y))
			return 0;
		constexpr float kMaxHalf = 65504.0f;
		return XMConvertFloatToHalf(std::clamp(uv.x, -kMaxHalf, kMaxHalf)) |
		       (uint32_t(XMConvertFloatToHalf(std::clamp(uv.y, -kMaxHalf, kMaxHalf))) << 16);
	}

	inline constexpr uint32_t kIlluminationUnitScales = DX12Native::kHitUnitScales;

	struct IlluminationPhysical
	{
		std::string normalPath, heightPath, featurePath, feature2Path;
		DX12Native::HitPhysicalParams params{};

		[[nodiscard]] size_t Bytes() const
		{
			return sizeof(*this) + normalPath.size() + heightPath.size() + featurePath.size() + feature2Path.size();
		}
		bool operator==(const IlluminationPhysical&) const = default;
	};

	struct IlluminationPart;
	using IlluminationLayers = std::array<IlluminationPart, DX12Native::kPhysicalLayerCount>;
	using IlluminationVertex = std::array<uint32_t, 2>;

	/** @brief One material range in the exact primitive order of a shadow BLAS. */
	struct IlluminationPart
	{
		uint32_t firstTriangle = 0;
		std::string path, glowPath, responsePath;
		float3 tint{ 1, 1, 1 }, emission{};
		uint32_t flags = 0;
		bool hasUV = false;
		// Baked meshes already encode the silhouette in their triangles. Translucent parts store their opacity here.
		uint32_t alphaCutoff = 0;
		uint32_t responseScales = kIlluminationUnitScales;

		/** @brief Reports a surface bright enough to light its surroundings. */
		[[nodiscard]] bool Glows() const
		{
			constexpr float kMinEmission = 0.1f;
			return std::max({ emission.x, emission.y, emission.z }) > kMinEmission;
		}

		std::shared_ptr<const IlluminationPhysical> physical;
		std::shared_ptr<const IlluminationLayers> layers;

		/** @brief Fabric and foliage may receive direct light through the reverse face. */
		[[nodiscard]] bool ThinSheet() const
		{
			return physical && !layers && !(flags & (kIlluminationTranslucent | kIlluminationGlass | kIlluminationCasterOnly)) &&
			       (physical->params.flags & (DX12Native::kPhysicalThin | DX12Native::kPhysicalFoliage)) != 0;
		}

		/** @brief Classify the opaque part once so visibility need not fetch the physical record per pixel. */
		[[nodiscard]] uint32_t DirectOwner(bool responseAvailable) const
		{
			using namespace DX12Native;
			if (layers || alphaCutoff || (flags & (kIlluminationTranslucent | kIlluminationGlass | kIlluminationCasterOnly)))
				return 0;
			const auto features = physical ? physical->params.flags : 0u;
			if (features & (kPhysicalSkin | kPhysicalHair | kPhysicalDecal | kPhysicalFoliage | kPhysicalThin | kPhysicalSubsurface))
				return 0;
			if (features & (kPhysicalParallax | kPhysicalComplex))
				return kIlluminationExtendedPart;
			const bool authored = (features & (kPhysicalMarked | kPhysicalProjected)) &&
			                      (features & (kPhysicalCoat | kPhysicalFuzz | kPhysicalGlint | kPhysicalProjected));
			return responseAvailable || authored ? kIlluminationPhysicalPart : 0u;
		}

		[[nodiscard]] size_t ExtraBytes() const;
		bool operator==(const IlluminationPart& other) const;
	};

	inline size_t IlluminationPart::ExtraBytes() const
	{
		auto bytes = path.size() + glowPath.size() + responsePath.size() + (physical ? physical->Bytes() : 0);
		if (layers)
			for (const auto& layer : *layers)
				bytes += sizeof(IlluminationPart) + layer.ExtraBytes();
		return bytes;
	}

	inline bool IlluminationPart::operator==(const IlluminationPart& other) const
	{
		return firstTriangle == other.firstTriangle && flags == other.flags && hasUV == other.hasUV &&
		       alphaCutoff == other.alphaCutoff && responseScales == other.responseScales && tint == other.tint &&
		       emission == other.emission && path == other.path && glowPath == other.glowPath && responsePath == other.responsePath &&
		       (physical == other.physical || (physical && other.physical && *physical == *other.physical)) &&
		       (layers == other.layers || (layers && other.layers && *layers == *other.layers));
	}

	/** @brief One model-space motion profile shared by all placements of the same mesh. */
	struct VegetationMotion
	{
		enum Kind : uint32_t
		{
			Grass,
			Billboard,
			Trunk
		};
		float3 root{};
		Kind kind = Grass;
		float3 tip{};
		float weight = 1;
		float4 response{};
	};
	static_assert(sizeof(VegetationMotion) == 48);

	/** @brief Packed UVs follow BLAS vertex order except on alpha-baked shapes, which retain one UV per triangle corner. */
	struct IlluminationCapture
	{
		std::vector<uint32_t> packedUVs;
		std::vector<IlluminationVertex> vertexData;
		std::vector<IlluminationPart> parts;
		std::vector<std::array<float, 12>> extraPlacements;
		uint64_t uvKey = 0;
		std::shared_ptr<const VegetationMotion> motion;

		/** @brief Compare immutable hit data independently of this frame's skinned positions. */
		[[nodiscard]] bool SameMovingSurface(const IlluminationCapture& other) const
		{
			return parts == other.parts && packedUVs == other.packedUVs && vertexData == other.vertexData;
		}

		/** @brief Distinguishes UV variants sharing identical positions and indices. */
		[[nodiscard]] static uint64_t UVKey(std::span<const uint32_t> values, std::span<const IlluminationVertex> attributes = {})
		{
			if (values.empty() && attributes.empty())
				return 0;
			auto key = values.empty() ? Util::ContentHash::Hash128{} : Util::ContentHash::HashBytes(values.data(), values.size_bytes());
			if (!attributes.empty())
				key = Util::ContentHash::CombineHashes(key, Util::ContentHash::HashBytes(attributes.data(), attributes.size_bytes()));
			return std::max<uint64_t>(1, key.low);
		}

		/** @brief A mixed actor instance needs any-hit filtering even when all of its textures are opaque. */
		[[nodiscard]] bool HasCutout() const
		{
			return std::ranges::any_of(parts, [](const auto& part) {
				return (part.flags & kIlluminationCasterOnly) || (part.alphaCutoff && !(part.flags & kIlluminationTranslucent));
			});
		}

		/** @brief Blended glass takes part in light tint only. */
		[[nodiscard]] bool HasTranslucent() const
		{
			return std::ranges::any_of(parts, [](const auto& part) { return (part.flags & kIlluminationTranslucent) != 0; });
		}

		/** @brief A mixed actor instance may contain both armor and thin cloth. */
		[[nodiscard]] bool HasThinSheet() const { return std::ranges::any_of(parts, &IlluminationPart::ThinSheet); }

		/** @brief Select moving geometry that needs UVs even when reflections are disabled. */
		[[nodiscard]] bool NeedsHitUVs(bool native) const
		{
			return std::ranges::any_of(parts, [native](const auto& part) {
				return part.alphaCutoff || (part.flags & kIlluminationTranslucent) || (native && (!part.responsePath.empty() || part.layers || part.physical || part.Glows()));
			});
		}

		/** @brief Reports a surface that may act as a lamp. */
		[[nodiscard]] bool Glows() const
		{
			return std::ranges::any_of(parts, [](const auto& part) { return part.Glows(); });
		}

		/** @brief Returns the size of the retained CPU snapshot. */
		[[nodiscard]] uint64_t Bytes() const
		{
			uint64_t bytes = sizeof(*this) + packedUVs.size() * sizeof(uint32_t) + parts.size() * sizeof(IlluminationPart) +
			                 extraPlacements.size() * sizeof(extraPlacements.front()) + vertexData.size() * sizeof(IlluminationVertex);
			for (const auto& part : parts)
				bytes += part.ExtraBytes();
			return bytes + (motion ? sizeof(VegetationMotion) : 0);
		}

		/** @brief Appends a validated actor part after skinning has rejected invalid triangles. */
		void Append(IlluminationCapture&& source, uint32_t firstTriangle, uint32_t firstVertex, uint32_t vertexCount)
		{
			const bool mapped = source.packedUVs.size() == vertexCount;
			packedUVs.resize(size_t(firstVertex) + vertexCount);
			if (mapped)
				std::ranges::copy(source.packedUVs, packedUVs.begin() + firstVertex);
			if (!vertexData.empty() || !source.vertexData.empty()) {
				vertexData.resize(packedUVs.size(), { UINT32_MAX, 0 });
				if (mapped && source.vertexData.size() == vertexCount)
					std::ranges::copy(source.vertexData, vertexData.begin() + firstVertex);
			}
			for (auto& part : source.parts) {
				part.firstTriangle += firstTriangle;
				part.hasUV &= mapped;
				parts.push_back(std::move(part));
			}
		}
	};

	struct IlluminationTerrainWeights;
	[[nodiscard]] IlluminationVertex IlluminationVertexWeights(const IlluminationTerrainWeights& weights, float3 position);

	/** @brief The dominant tile is retained only for consumers without vertex attributes. */
	struct IlluminationLandscape
	{
		std::shared_ptr<const IlluminationLayers> layers;
		std::shared_ptr<const IlluminationTerrainWeights> weights;
		decltype(&IlluminationVertexWeights) sampleWeights = nullptr;
		uint32_t weightOffset = UINT32_MAX;

		[[nodiscard]] IlluminationVertex VertexWeights(const uint8_t* vertex, uint32_t stride) const
		{
			IlluminationVertex packed{};
			if (weights && sampleWeights && stride >= sizeof(float3)) {
				float3 position;
				std::memcpy(&position, vertex, sizeof(position));
				packed = sampleWeights(*weights, position);
				if (packed[0] || packed[1])
					return packed;
			}
			if (stride >= sizeof(packed) && weightOffset == stride - sizeof(packed)) {
				std::memcpy(packed.data(), vertex + weightOffset, sizeof(packed));
				if (ValidPackedLandscapeWeights(packed))
					return { packed[0], packed[1] & UINT16_MAX };
			}
			return { UINT8_MAX, 0 };
		}

		[[nodiscard]] size_t DominantLayer(std::span<const IlluminationVertex> data) const
		{
			std::array<uint64_t, DX12Native::kPhysicalLayerCount> sums{};
			for (const auto& packed : data)
				for (size_t layer = 0; layer < sums.size(); ++layer)
					sums[layer] += (packed[layer / 4] >> ((layer % 4) * 8)) & UINT8_MAX;
			size_t best = 0;
			for (size_t layer = 1; layer < sums.size(); ++layer)
				if (!(*layers)[layer].path.empty() && ((*layers)[best].path.empty() || sums[layer] > sums[best]))
					best = layer;
			return best;
		}
	};

	/** @brief Immutable material and vertex layout captured while the engine owns the source. */
	struct IlluminationSource
	{
		IlluminationPart material;
		uint32_t uvOffset = UINT32_MAX, colorOffset = UINT32_MAX;
		float2 scale{ 1, 1 }, offset{};
		std::shared_ptr<const IlluminationLandscape> landscape;
		std::shared_ptr<const VegetationMotion> motion;

		/** @brief Bound the decoded CPU allocation before choosing the dominant terrain layer. */
		[[nodiscard]] uint64_t DecodedBytes(size_t count) const
		{
			size_t bytes = sizeof(IlluminationCapture) + sizeof(IlluminationPart) + material.ExtraBytes() + count * sizeof(uint32_t);
			if (landscape || colorOffset != UINT32_MAX)
				bytes += count * sizeof(IlluminationVertex);
			if (landscape && landscape->layers) {
				size_t largest = 0;
				for (const auto& layer : *landscape->layers) {
					const auto extra = layer.ExtraBytes();
					largest = std::max(largest, extra);
					bytes += sizeof(IlluminationPart) + extra;
				}
				bytes += largest;
			}
			return bytes + (motion ? sizeof(VegetationMotion) : 0);
		}

		/** @brief Decodes the same vertex order as the BLAS, preserving paint weights or vertex tint. */
		[[nodiscard]] std::shared_ptr<IlluminationCapture> Decode(std::span<const uint8_t> vertices, uint32_t stride, bool moving = false) const
		{
			auto capture = std::make_shared<IlluminationCapture>();
			capture->motion = motion;
			auto& part = capture->parts.emplace_back(material);
			if (!stride || vertices.empty() || vertices.size() % stride)
				return capture;
			auto& attributes = capture->vertexData;
			if (landscape && landscape->layers) {
				attributes.reserve(vertices.size() / stride);
				for (size_t i = 0; i < vertices.size(); i += stride)
					attributes.push_back(landscape->VertexWeights(vertices.data() + i, stride));
				const auto& fallback = (*landscape->layers)[landscape->DominantLayer(attributes)];
				if (!fallback.path.empty()) {
					part = fallback;
					part.flags |= material.flags & kIlluminationProjectedSnow;
				}
				part.layers = landscape->layers;
			} else if (stride >= sizeof(uint32_t) && colorOffset <= stride - sizeof(uint32_t)) {
				attributes.resize(vertices.size() / stride);
				for (size_t i = 0; i < attributes.size(); ++i)
					std::memcpy(&attributes[i][0], vertices.data() + i * stride + colorOffset, sizeof(uint32_t));
			}
			const auto finish = [&]() {
				if (!moving)
					capture->uvKey = IlluminationCapture::UVKey(capture->packedUVs, attributes);
				return capture;
			};
			using PackedUV = std::array<uint16_t, 2>;
			if (stride < sizeof(PackedUV) || uvOffset > stride - sizeof(PackedUV))
				return finish();
			const bool authored = scale.x == 1 && scale.y == 1 && offset.x == 0 && offset.y == 0;
			capture->packedUVs.reserve(vertices.size() / stride);
			for (size_t i = uvOffset; i < vertices.size(); i += stride) {
				PackedUV uv;
				std::memcpy(uv.data(), vertices.data() + i, sizeof(uv));
				constexpr uint16_t kHalfExponent = 0x7c00;
				if ((uv[0] & kHalfExponent) == kHalfExponent || (uv[1] & kHalfExponent) == kHalfExponent) {
					capture->packedUVs.clear();
					return finish();
				}
				if (authored) {
					capture->packedUVs.push_back(std::bit_cast<uint32_t>(uv));
					continue;
				}
				const auto u = DirectX::PackedVector::XMConvertHalfToFloat(uv[0]) * scale.x + offset.x;
				const auto v = DirectX::PackedVector::XMConvertHalfToFloat(uv[1]) * scale.y + offset.y;
				if (!std::isfinite(u) || !std::isfinite(v)) {
					capture->packedUVs.clear();
					return finish();
				}
				capture->packedUVs.push_back(PackHitUV({ u, v }));
			}
			part.hasUV = true;
			return finish();
		}
	};
}
