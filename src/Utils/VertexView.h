#pragma once

#include "Game.h"
#include "VertexDecode.h"

#include <bit>

namespace Util
{
	/** @brief Positions in a mesh's CPU vertex copy. */
	struct VertexView
	{
		const uint8_t* raw = nullptr;
		uint32_t stride = 0;
		uint32_t count = 0;
		const void* vertexBuffer = nullptr;
		bool halfPrecision = false;

		RE::NiPoint3 operator()(uint32_t a_index) const
		{
			const auto position = DecodeVertexPosition(raw + static_cast<size_t>(a_index) * stride, halfPrecision);
			return { position[0], position[1], position[2] };
		}
	};

	namespace detail
	{
		inline constexpr uint32_t kHalfPositionBytes = 8;

		inline bool FillVertexView(RE::BSGraphics::TriShape* a_rendererData, RE::BSTriShape* a_triShape,
			uint32_t a_stride, bool a_halfPrecision, VertexView& a_out)
		{
			a_out = { a_rendererData->rawVertexData, a_stride, a_triShape->GetTrishapeRuntimeData().vertexCount,
				a_rendererData->vertexBuffer, a_halfPrecision };
			return a_out.count > 0;
		}
	}

	/** @brief Views a shape's CPU vertices; false if absent or packed. */
	inline bool GetVertices(RE::BSGeometry* a_geometry, VertexView& a_out)
	{
		auto rendererData = a_geometry->GetGeometryRuntimeData().rendererData;
		auto triShape = a_geometry->AsTriShape();
		if (!rendererData || !rendererData->rawVertexData || !rendererData->vertexBuffer || !triShape)
			return false;

		// Float4 positions at offset 0; grass omits VF_FULLPREC, so test layout
		auto& desc = rendererData->vertexDesc;
		const uint32_t stride = desc.GetSize();
		if (stride < 16 || desc.GetAttributeOffset(RE::BSGraphics::Vertex::Attribute::VA_TEXCOORD0) != 16)
			return false;

		return detail::FillVertexView(rendererData, triShape, stride, false, a_out);
	}

	/** @brief Views a shape's CPU vertices at full or half precision, as its descriptor declares; false if absent or in another layout. */
	inline bool GetVerticesAnyPrecision(RE::BSGeometry* a_geometry, VertexView& a_out)
	{
		auto rendererData = a_geometry->GetGeometryRuntimeData().rendererData;
		auto triShape = a_geometry->AsTriShape();
		if (!rendererData || !rendererData->rawVertexData || !triShape)
			return false;

		auto& desc = rendererData->vertexDesc;
		const uint32_t stride = VertexStrideFromDesc(std::bit_cast<uint64_t>(desc));
		const uint32_t positionBytes = VertexPositionBytes(desc, stride);
		if (!desc.HasFlag(RE::BSGraphics::Vertex::VF_VERTEX) || positionBytes == 0)
			return false;

		return detail::FillVertexView(rendererData, triShape, stride, positionBytes == detail::kHalfPositionBytes, a_out);
	}
}
