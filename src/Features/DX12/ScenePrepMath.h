#pragma once

#include "Utils/GameConstants.h"
#include "Utils/Hash.h"
#include "Utils/StringUtils.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace DX12
{
	/** @brief Resolves the index slice for a BSMeshLODTriShape LOD mode. */
	[[nodiscard]] inline std::optional<std::pair<uint32_t, uint32_t>> ResolveMeshLODSlice(
		uint8_t a_lodMode, std::span<const uint32_t, 3> a_lodTriangleCounts, uint32_t a_totalTriangles) noexcept
	{
		if ((a_lodMode & Util::kMeshLODSingleLevel) != 0) {
			if (a_lodTriangleCounts[0] > 0 && a_lodTriangleCounts[0] <= a_totalTriangles)
				return std::pair{ 0u, a_lodTriangleCounts[0] * 3u };
			const uint32_t level = static_cast<uint32_t>(a_lodMode & ~Util::kMeshLODSingleLevel);
			if (level >= 3u)
				return std::nullopt;
			uint64_t prefix = 0;
			for (uint32_t i = 0; i < level; ++i)
				prefix += uint64_t(a_lodTriangleCounts[i]) * 3u;
			const uint64_t count = uint64_t(a_lodTriangleCounts[level]) * 3u;
			if (count == 0 || prefix + count > uint64_t(a_totalTriangles) * 3u)
				return std::nullopt;
			return std::pair{ static_cast<uint32_t>(prefix), static_cast<uint32_t>(count) };
		}
		const uint64_t sum = uint64_t(a_lodTriangleCounts[0]) + a_lodTriangleCounts[1] + a_lodTriangleCounts[2];
		const uint64_t tris = (sum > 0 && sum <= a_totalTriangles) ? sum : uint64_t(a_totalTriangles);
		if (tris == 0 || tris > (std::numeric_limits<uint32_t>::max() / 3u))
			return std::nullopt;
		return std::pair{ 0u, static_cast<uint32_t>(tris * 3u) };
	}

	/** @brief Decodes interleaved float3 positions and u16 triangle indices with validation. */
	[[nodiscard]] inline bool DecodeRawMeshBuffers(
		const uint8_t* a_rawVertices, uint32_t a_vertexCount, uint32_t a_stride,
		const uint16_t* a_rawIndices, uint32_t a_firstIndex, uint32_t a_indexCount,
		std::vector<float3>& a_outPositions, std::vector<uint32_t>& a_outIndices)
	{
		a_outPositions.clear();
		a_outIndices.clear();
		if (!a_rawVertices || !a_rawIndices || a_stride < 16 || a_stride > 256 ||
			a_vertexCount == 0 || a_vertexCount > 65535u ||
			a_indexCount < 3 || (a_indexCount % 3u) != 0 || a_indexCount > 65535u * 3u)
			return false;

		a_outPositions.reserve(a_vertexCount);
		for (uint32_t v = 0; v < a_vertexCount; ++v) {
			float xyz[3];
			std::memcpy(xyz, a_rawVertices + size_t(v) * a_stride, sizeof(xyz));
			if (!std::isfinite(xyz[0]) || !std::isfinite(xyz[1]) || !std::isfinite(xyz[2])) {
				a_outPositions.clear();
				return false;
			}
			a_outPositions.push_back(float3{ xyz[0], xyz[1], xyz[2] });
		}

		a_outIndices.reserve(a_indexCount);
		for (uint32_t i = 0; i < a_indexCount; ++i) {
			const uint16_t idx = a_rawIndices[size_t(a_firstIndex) + i];
			if (idx >= a_vertexCount) {
				a_outPositions.clear();
				a_outIndices.clear();
				return false;
			}
			a_outIndices.push_back(idx);
		}
		return true;
	}

	/** @brief Scale, rotation and translation of a prepared shape. */
	struct AffineTransform
	{
		std::array<std::array<float, 3>, 3> rotate{ { { 1.f, 0.f, 0.f }, { 0.f, 1.f, 0.f }, { 0.f, 0.f, 1.f } } };
		float3 translate{};
		float scale = 1.0f;
	};

	/** @brief Builds an affine transform from Euler angles in placement order. */
	[[nodiscard]] inline std::optional<AffineTransform> PlacementFromEulerXYZ(
		const float3& a_position, const float3& a_rotation, float a_scale) noexcept
	{
		if (!std::isfinite(a_position.x) || !std::isfinite(a_position.y) || !std::isfinite(a_position.z) ||
			!std::isfinite(a_rotation.x) || !std::isfinite(a_rotation.y) || !std::isfinite(a_rotation.z) ||
			!std::isfinite(a_scale) || a_scale <= 0.0f)
			return std::nullopt;

		const float sx = std::sin(a_rotation.x), cx = std::cos(a_rotation.x);
		const float sy = std::sin(a_rotation.y), cy = std::cos(a_rotation.y);
		const float sz = std::sin(a_rotation.z), cz = std::cos(a_rotation.z);

		AffineTransform result;
		result.rotate[0] = { cy * cz, cy * sz, -sy };
		result.rotate[1] = { sx * sy * cz - cx * sz, sx * sy * sz + cx * cz, sx * cy };
		result.rotate[2] = { cx * sy * cz + sx * sz, cx * sy * sz - sx * cz, cx * cy };
		result.translate = a_position;
		result.scale = a_scale;
		return result;
	}

	/** @brief Composes a parent and local affine transform. */
	[[nodiscard]] inline AffineTransform ComposeAffine(
		const AffineTransform& a_parent, const AffineTransform& a_local) noexcept
	{
		AffineTransform result;
		result.scale = a_parent.scale * a_local.scale;
		for (size_t r = 0; r < 3; ++r) {
			for (size_t c = 0; c < 3; ++c) {
				result.rotate[r][c] = a_parent.rotate[r][0] * a_local.rotate[0][c] +
				                      a_parent.rotate[r][1] * a_local.rotate[1][c] +
				                      a_parent.rotate[r][2] * a_local.rotate[2][c];
			}
		}
		const float lx = a_local.translate.x, ly = a_local.translate.y, lz = a_local.translate.z;
		result.translate = float3{
			a_parent.translate.x + (a_parent.rotate[0][0] * lx + a_parent.rotate[0][1] * ly + a_parent.rotate[0][2] * lz) * a_parent.scale,
			a_parent.translate.y + (a_parent.rotate[1][0] * lx + a_parent.rotate[1][1] * ly + a_parent.rotate[1][2] * lz) * a_parent.scale,
			a_parent.translate.z + (a_parent.rotate[2][0] * lx + a_parent.rotate[2][1] * ly + a_parent.rotate[2][2] * lz) * a_parent.scale
		};
		return result;
	}

	/** @brief Converts an affine transform to a row-major 3x4 matrix. */
	[[nodiscard]] inline std::array<float, 12> TransformToRows3x4(const AffineTransform& a_transform) noexcept
	{
		std::array<float, 12> out{};
		for (size_t r = 0; r < 3; ++r)
			for (size_t c = 0; c < 3; ++c)
				out[4 * r + c] = a_transform.rotate[r][c] * a_transform.scale;
		out[3] = a_transform.translate.x;
		out[7] = a_transform.translate.y;
		out[11] = a_transform.translate.z;
		return out;
	}

	/** @brief Reports whether a finite 3x4 transform has a nonsingular rotation. */
	[[nodiscard]] inline bool IsInvertibleTransform3x4(const std::array<float, 12>& a_rows) noexcept
	{
		for (float value : a_rows)
			if (!std::isfinite(value))
				return false;
		const float c00 = a_rows[5] * a_rows[10] - a_rows[6] * a_rows[9];
		const float c01 = a_rows[4] * a_rows[10] - a_rows[6] * a_rows[8];
		const float c02 = a_rows[4] * a_rows[9] - a_rows[5] * a_rows[8];
		const float det = a_rows[0] * c00 - a_rows[1] * c01 + a_rows[2] * c02;
		return std::isfinite(det) && std::abs(det) > 1e-8f;
	}

	/** @brief Reports whether a point lies inside a subcell. */
	[[nodiscard]] inline bool InsideSubcellXY(
		double a_x, double a_y, int64_t a_tileX, int64_t a_tileY, uint32_t a_size) noexcept
	{
		if (!std::isfinite(a_x) || !std::isfinite(a_y) || !a_size)
			return false;
		const double s = double(a_size);
		return a_x >= double(a_tileX) * s && a_x < double(a_tileX + 1) * s &&
		       a_y >= double(a_tileY) * s && a_y < double(a_tileY + 1) * s;
	}

	/** @brief Reports whether a point lies within the candidate halo of a subcell. */
	[[nodiscard]] inline bool InCandidateHaloXY(
		double a_x, double a_y, int64_t a_tileX, int64_t a_tileY, uint32_t a_size, int64_t a_haloTiles = 2) noexcept
	{
		if (!std::isfinite(a_x) || !std::isfinite(a_y) || !a_size)
			return false;
		const double s = double(a_size);
		return a_x >= double(a_tileX - a_haloTiles) * s && a_x < double(a_tileX + a_haloTiles + 1) * s &&
		       a_y >= double(a_tileY - a_haloTiles) * s && a_y < double(a_tileY + a_haloTiles + 1) * s;
	}

	/** @brief Reports whether a transformed mesh AABB overlaps a subcell, or nullopt for invalid input. */
	[[nodiscard]] inline std::optional<bool> OverlapsSubcellXY(
		std::span<const float3> a_positions, const std::array<float, 12>& a_rows,
		int64_t a_tileX, int64_t a_tileY, uint32_t a_size) noexcept
	{
		if (a_positions.empty() || !a_size)
			return std::nullopt;
		double lowX = std::numeric_limits<double>::infinity();
		double lowY = std::numeric_limits<double>::infinity();
		double highX = -std::numeric_limits<double>::infinity();
		double highY = -std::numeric_limits<double>::infinity();
		for (const auto& p : a_positions) {
			const double wx = double(a_rows[0]) * p.x + double(a_rows[1]) * p.y + double(a_rows[2]) * p.z + double(a_rows[3]);
			const double wy = double(a_rows[4]) * p.x + double(a_rows[5]) * p.y + double(a_rows[6]) * p.z + double(a_rows[7]);
			if (!std::isfinite(wx) || !std::isfinite(wy))
				return std::nullopt;
			lowX = std::min(lowX, wx);
			lowY = std::min(lowY, wy);
			highX = std::max(highX, wx);
			highY = std::max(highY, wy);
		}
		const double s = double(a_size);
		return lowX < double(a_tileX + 1) * s && highX >= double(a_tileX) * s &&
		       lowY < double(a_tileY + 1) * s && highY >= double(a_tileY) * s;
	}

	/** @brief Two-dimensional bounds used to cull preparation geometry. */
	struct PreparationBounds
	{
		double minX = std::numeric_limits<double>::infinity(), minY = minX;
		double maxX = -minX, maxY = -minY;

		/** @brief Reports whether the bounds are finite and ordered. */
		[[nodiscard]] bool Valid() const noexcept
		{
			return std::isfinite(minX) && std::isfinite(minY) &&
			       std::isfinite(maxX) && std::isfinite(maxY) && minX <= maxX && minY <= maxY;
		}

		/** @brief Grows the bounds to include one point. */
		void Include(double x, double y) noexcept
		{
			minX = std::min(minX, x);
			minY = std::min(minY, y);
			maxX = std::max(maxX, x);
			maxY = std::max(maxY, y);
		}

		/** @brief Grows the bounds to include a circle, rejecting invalid input. */
		[[nodiscard]] bool IncludeSphere(double x, double y, double radius) noexcept
		{
			if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(radius) || radius <= 0 ||
				!std::isfinite(x - radius) || !std::isfinite(x + radius) ||
				!std::isfinite(y - radius) || !std::isfinite(y + radius))
				return false;
			Include(x - radius, y - radius);
			Include(x + radius, y + radius);
			return true;
		}

		/** @brief Reports whether the bounds may overlap a subcell, true when unknown. */
		[[nodiscard]] bool MayOverlap(int64_t x, int64_t y, uint32_t size) const noexcept
		{
			if (!Valid() || !size)
				return true;
			const double s = size;
			return minX < (double(x) + 1) * s && maxX >= double(x) * s &&
			       minY < (double(y) + 1) * s && maxY >= double(y) * s;
		}
	};

	/** @brief Exterior cell coordinate range covered by a subcell. */
	struct ExteriorCellWindow
	{
		int32_t minCellX = 0, maxCellX = 0, minCellY = 0, maxCellY = 0;
	};

	/** @brief Computes the exterior cell window intersecting a subcell. */
	[[nodiscard]] inline ExteriorCellWindow SubcellExteriorCellWindow(
		int64_t a_tileX, int64_t a_tileY, uint32_t a_size, int32_t a_haloCells = 0) noexcept
	{
		const double s = double(a_size);
		return {
			int32_t(std::floor((double(a_tileX) * s) / Util::ExteriorCellSize)) - a_haloCells,
			int32_t(std::floor((double(a_tileX + 1) * s - 1.0) / Util::ExteriorCellSize)) + a_haloCells,
			int32_t(std::floor((double(a_tileY) * s) / Util::ExteriorCellSize)) - a_haloCells,
			int32_t(std::floor((double(a_tileY + 1) * s - 1.0) / Util::ExteriorCellSize)) + a_haloCells
		};
	}

	/** @brief Normalizes and validates a NIF path under the meshes folder. */
	[[nodiscard]] inline std::optional<std::string> NormalizeNifPath(std::string_view a_rawPath)
	{
		auto isSpace = [](unsigned char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
		while (!a_rawPath.empty() && isSpace(static_cast<unsigned char>(a_rawPath.front())))
			a_rawPath.remove_prefix(1);
		while (!a_rawPath.empty() && isSpace(static_cast<unsigned char>(a_rawPath.back())))
			a_rawPath.remove_suffix(1);
		if (a_rawPath.empty() || a_rawPath.size() > 260)
			return std::nullopt;

		std::string normalized;
		normalized.reserve(a_rawPath.size() + 7);
		for (char ch : a_rawPath) {
			const unsigned char uch = static_cast<unsigned char>(ch);
			if (uch < 0x20 || ch == ':')
				return std::nullopt;
			normalized.push_back(ch == '/' ? '\\' : ch);
		}
		if (normalized.front() == '\\' || normalized.back() == '\\')
			return std::nullopt;

		size_t start = 0;
		while (start < normalized.size()) {
			const size_t sep = normalized.find('\\', start);
			const std::string_view segment = sep == std::string::npos ?
			                                     std::string_view(normalized).substr(start) :
			                                     std::string_view(normalized).substr(start, sep - start);
			if (!Util::IsSinglePathComponent(segment))
				return std::nullopt;
			if (sep == std::string::npos)
				break;
			start = sep + 1;
		}

		if (normalized.size() < 5 || !Util::IEndsWith(normalized, Util::kMeshExtension))
			return std::nullopt;

		const std::string meshesPrefix = std::string(Util::kMeshFolder) + '\\';
		if (Util::IStartsWith(normalized, meshesPrefix))
			normalized.replace(0, meshesPrefix.size(), meshesPrefix);
		else
			normalized.insert(0, meshesPrefix);

		if (normalized.size() > 260)
			return std::nullopt;
		return normalized;
	}

	/** @brief Creates a stable non-zero identity from an owner form and shape ordinal. */
	[[nodiscard]] constexpr uint64_t MakeShapeIdentity(uint32_t a_ownerFormID, uint32_t a_shapeOrdinal) noexcept
	{
		uint64_t hash = Util::kFnv1a64Basis;
		Util::AppendFnv1a64LittleEndian(hash, a_ownerFormID);
		Util::AppendFnv1a64Byte(hash, 0xFFu);
		Util::AppendFnv1a64LittleEndian(hash, a_shapeOrdinal);
		return hash ? hash : 1;
	}
}
