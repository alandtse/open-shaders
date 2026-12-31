#include "CoatingUnwrap.h"
#include "Utils/MathUtils.h"
#include "xatlas.h"
#include <DirectXPackedVector.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>

namespace ScreenSpacePhysicalParticles::CoatingUnwrap
{
	namespace
	{
		constexpr std::uint32_t kAtlasResolution = 128;
		constexpr std::uint32_t kAtlasPadding = 2;
		constexpr std::uint32_t kFullPrecisionPositionBytes = 16;
	}

	std::optional<Vertex> ReadVertex(const VertexSource& source, std::int64_t index)
	{
		Vertex vertex;
		const std::int64_t address = source.offset + index * source.stride;
		const std::uint64_t end = std::max<std::uint64_t>(source.positionBytes, std::uint64_t(source.uvOffset) + sizeof(vertex.materialUV));
		if (address < 0 || std::uint64_t(address) + end > source.buffer.size())
			return std::nullopt;
		const auto* data = source.buffer.data() + address;
		if (!source.positionBytes) {
			if (index < 0 || std::uint64_t(index) >= source.dynamicPositions.size())
				return std::nullopt;
			vertex.position = source.dynamicPositions[static_cast<std::size_t>(index)];
		} else if (source.positionBytes == kFullPrecisionPositionBytes) {
			std::memcpy(vertex.position.data(), data, sizeof(vertex.position));
		} else {
			std::array<std::uint16_t, 3> half;
			std::memcpy(half.data(), data, sizeof(half));
			std::ranges::transform(half, vertex.position.begin(), DirectX::PackedVector::XMConvertHalfToFloat);
		}
		std::memcpy(&vertex.materialUV, data + source.uvOffset, sizeof(vertex.materialUV));
		return vertex;
	}

	Result Generate(const std::vector<Mesh>& meshes, std::array<float, 2>* unitsPerUV)
	{
		std::unique_ptr<xatlas::Atlas, decltype(&xatlas::Destroy)> atlas(xatlas::Create(), xatlas::Destroy);
		if (meshes.empty())
			return {};
		for (const auto& mesh : meshes) {
			if (mesh.positions.empty() || mesh.indices.empty() || mesh.indices.size() % 3)
				return {};
			for (auto index : mesh.indices)
				if (index >= mesh.positions.size())
					return {};
			for (const auto& p : mesh.positions)
				for (float component : p)
					if (!std::isfinite(component))
						return {};
			xatlas::MeshDecl decl;
			decl.vertexPositionData = mesh.positions.data();
			decl.vertexPositionStride = sizeof(mesh.positions[0]);
			decl.vertexCount = static_cast<uint32_t>(mesh.positions.size());
			decl.indexData = mesh.indices.data();
			decl.indexCount = static_cast<uint32_t>(mesh.indices.size());
			decl.indexFormat = xatlas::IndexFormat::UInt32;
			if (xatlas::AddMesh(atlas.get(), decl) != xatlas::AddMeshError::Success)
				return {};
		}
		xatlas::PackOptions packing;
		packing.resolution = kAtlasResolution;
		packing.padding = kAtlasPadding;
		xatlas::Generate(atlas.get(), {}, packing);
		if (atlas->atlasCount != 1 || !atlas->width || !atlas->height)
			return {};
		if (unitsPerUV)
			*unitsPerUV = { static_cast<float>(atlas->width) / atlas->texelsPerUnit, static_cast<float>(atlas->height) / atlas->texelsPerUnit };
		Result result(meshes.size());
		for (size_t m = 0; m < meshes.size(); ++m) {
			const auto& output = atlas->meshes[m];
			const auto& input = meshes[m];
			if (output.indexCount != input.indices.size())
				return {};
			result[m].resize(output.indexCount / 3);
			for (uint32_t face = 0; face < output.indexCount / 3; ++face) {
				const auto& a = input.positions[input.indices[face * 3]];
				const auto& b = input.positions[input.indices[face * 3 + 1]];
				const auto& c = input.positions[input.indices[face * 3 + 2]];
				double e[3], f[3], ee = 0, ef = 0, ff = 0;
				for (int k = 0; k < 3; ++k) {
					e[k] = double(b[k]) - a[k];
					f[k] = double(c[k]) - a[k];
					ee += e[k] * e[k];
					ef += e[k] * f[k];
					ff += f[k] * f[k];
				}
				const double determinant = ee * ff - ef * ef;
				auto& triangle = result[m][face];
				triangle.u[3] = triangle.v[3] = -1;
				if (determinant <= Util::kDegenerateDeterminantEpsilon)
					continue;
				const auto* vertices = output.vertexArray;
				const auto& ua = vertices[output.indexArray[face * 3]];
				const auto& ub = vertices[output.indexArray[face * 3 + 1]];
				const auto& uc = vertices[output.indexArray[face * 3 + 2]];
				if (ua.atlasIndex < 0 || ub.atlasIndex < 0 || uc.atlasIndex < 0)
					continue;
				for (int axis = 0; axis < 2; ++axis) {
					auto& row = axis ? triangle.v : triangle.u;
					const double size = axis ? atlas->height : atlas->width;
					row[3] = static_cast<float>(ua.uv[axis] / size);
					for (int k = 0; k < 3; ++k) {
						row[k] = static_cast<float>(((ub.uv[axis] - ua.uv[axis]) * (ff * e[k] - ef * f[k]) +
														(uc.uv[axis] - ua.uv[axis]) * (ee * f[k] - ef * e[k])) /
													(determinant * size));
						row[3] -= row[k] * a[k];
					}
				}
			}
		}
		return result;
	}
}
