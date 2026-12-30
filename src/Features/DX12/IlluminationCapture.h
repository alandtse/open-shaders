#pragma once

#include "../../../package/Shaders/Common/IlluminationHit.hlsli"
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

		bool operator==(const IlluminationPart&) const = default;
	};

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
		std::vector<IlluminationPart> parts;
		std::vector<std::array<float, 12>> extraPlacements;
		uint64_t uvKey = 0;
		std::shared_ptr<const VegetationMotion> motion;

		/** @brief Compare immutable hit data independently of this frame's skinned positions. */
		[[nodiscard]] bool SameMovingSurface(const IlluminationCapture& other) const
		{
			return parts == other.parts && packedUVs == other.packedUVs;
		}

		/** @brief Distinguishes UV variants sharing identical positions and indices. */
		[[nodiscard]] static uint64_t UVKey(std::span<const uint32_t> values)
		{
			return values.empty() ? 0 : std::max<uint64_t>(1, Util::ContentHash::HashBytes(values.data(), values.size_bytes()).low);
		}

		/** @brief Detect material ranges that need a texture alpha test. */
		[[nodiscard]] bool HasCutout() const
		{
			return std::ranges::any_of(parts, [](const auto& part) { return part.alphaCutoff != 0 && !(part.flags & kIlluminationTranslucent); });
		}

		/** @brief Blended glass takes part in light tint only. */
		[[nodiscard]] bool HasTranslucent() const
		{
			return std::ranges::any_of(parts, [](const auto& part) { return (part.flags & kIlluminationTranslucent) != 0; });
		}

		/** @brief Select moving geometry that needs UVs even when reflections are disabled. */
		[[nodiscard]] bool NeedsHitUVs(bool native) const
		{
			return std::ranges::any_of(parts, [native](const auto& part) {
				return part.alphaCutoff || (part.flags & kIlluminationTranslucent) || (native && !part.responsePath.empty());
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
			                 extraPlacements.size() * sizeof(extraPlacements.front());
			for (const auto& part : parts)
				bytes += part.path.size() + part.glowPath.size() + part.responsePath.size();
			return bytes + (motion ? sizeof(VegetationMotion) : 0);
		}

		/** @brief Appends a validated actor part after skinning has rejected invalid triangles. */
		void Append(IlluminationCapture&& source, uint32_t firstTriangle, uint32_t firstVertex, uint32_t vertexCount)
		{
			const bool mapped = source.packedUVs.size() == vertexCount;
			packedUVs.resize(size_t(firstVertex) + vertexCount);
			if (mapped)
				std::ranges::copy(source.packedUVs, packedUVs.begin() + firstVertex);
			for (auto& part : source.parts) {
				part.firstTriangle += firstTriangle;
				part.hasUV &= mapped;
				parts.push_back(std::move(part));
			}
		}
	};

	/** @brief A terrain proxy uses the most heavily painted available diffuse tile per mesh. */
	struct IlluminationLandscape
	{
		std::array<std::string, 6> paths, responsePaths;
		uint32_t weightOffset = UINT32_MAX;

		[[nodiscard]] size_t DominantLayer(std::span<const uint8_t> vertices, uint32_t stride) const
		{
			std::array<uint64_t, 6> weights{};
			using PackedWeights = std::array<uint32_t, 2>;
			if (stride >= sizeof(PackedWeights) && weightOffset == stride - sizeof(PackedWeights) && vertices.size() % stride == 0) {
				for (size_t i = weightOffset; i < vertices.size(); i += stride) {
					PackedWeights packed;
					std::memcpy(packed.data(), vertices.data() + i, sizeof(packed));
					if (ValidPackedLandscapeWeights(packed))
						for (size_t layer = 0; layer < weights.size(); ++layer)
							weights[layer] += vertices[i + layer];
				}
			}
			size_t best = 0;
			for (size_t layer = 1; layer < paths.size(); ++layer)
				if (!paths[layer].empty() && (paths[best].empty() || weights[layer] > weights[best]))
					best = layer;
			return best;
		}
	};

	/** @brief Immutable material and vertex layout captured while the engine owns the source. */
	struct IlluminationSource
	{
		IlluminationPart material;
		uint32_t uvOffset = UINT32_MAX;
		float2 scale{ 1, 1 }, offset{};
		std::shared_ptr<const IlluminationLandscape> landscape;
		std::shared_ptr<const VegetationMotion> motion;

		/** @brief Bound the decoded CPU allocation before choosing the dominant terrain layer. */
		[[nodiscard]] uint64_t DecodedBytes(size_t count) const
		{
			size_t pathLength = material.path.size() + material.responsePath.size();
			if (landscape)
				for (size_t i = 0; i < landscape->paths.size(); ++i)
					pathLength = std::max(pathLength, landscape->paths[i].size() + landscape->responsePaths[i].size());
			return sizeof(IlluminationCapture) + sizeof(IlluminationPart) + count * sizeof(uint32_t) +
			       pathLength + material.glowPath.size() + (motion ? sizeof(VegetationMotion) : 0);
		}

		/** @brief Decodes just the diffuse coordinates from a bounded interleaved stream. */
		[[nodiscard]] std::shared_ptr<IlluminationCapture> Decode(std::span<const uint8_t> vertices, uint32_t stride, bool moving = false) const
		{
			auto capture = std::make_shared<IlluminationCapture>();
			capture->motion = motion;
			auto& part = capture->parts.emplace_back(material);
			if (landscape) {
				const auto layer = landscape->DominantLayer(vertices, stride);
				const auto& path = landscape->paths[layer];
				if (!path.empty()) {
					part.path = path;
					part.responsePath = landscape->responsePaths[layer];
					part.flags = (part.flags & kIlluminationProjectedSnow) | IlluminationSurface(path);
				}
			}
			using PackedUV = std::array<uint16_t, 2>;
			if (stride < sizeof(PackedUV) || uvOffset > stride - sizeof(PackedUV) || vertices.empty() || vertices.size() % stride)
				return capture;
			const bool authored = scale.x == 1 && scale.y == 1 && offset.x == 0 && offset.y == 0;
			capture->packedUVs.reserve(vertices.size() / stride);
			for (size_t i = uvOffset; i < vertices.size(); i += stride) {
				PackedUV uv;
				std::memcpy(uv.data(), vertices.data() + i, sizeof(uv));
				constexpr uint16_t kHalfExponent = 0x7c00;
				if ((uv[0] & kHalfExponent) == kHalfExponent || (uv[1] & kHalfExponent) == kHalfExponent) {
					capture->packedUVs.clear();
					return capture;
				}
				if (authored) {
					capture->packedUVs.push_back(std::bit_cast<uint32_t>(uv));
					continue;
				}
				const auto u = DirectX::PackedVector::XMConvertHalfToFloat(uv[0]) * scale.x + offset.x;
				const auto v = DirectX::PackedVector::XMConvertHalfToFloat(uv[1]) * scale.y + offset.y;
				if (!std::isfinite(u) || !std::isfinite(v)) {
					capture->packedUVs.clear();
					return capture;
				}
				capture->packedUVs.push_back(PackHitUV({ u, v }));
			}
			part.hasUV = true;
			if (!moving)
				capture->uvKey = IlluminationCapture::UVKey(capture->packedUVs);
			return capture;
		}
	};
}
