#pragma once

#include "RE/B/BSShaderMaterial.h"
#include "RE/B/BSShaderProperty.h"
#include "RE/V/VertexDesc.h"

namespace DX12::IlluminationTerrain
{
	inline bool IsLayeredTerrain(RE::BSShaderMaterial::Feature feature)
	{
		using Feature = RE::BSShaderMaterial::Feature;
		return feature == Feature::kMultiTexLand || feature == Feature::kMultiTexLandLODBlend;
	}

	// Landscape alpha channels control the paint and LOD transition, never visibility.
	inline bool IsTerrain(const RE::BSShaderProperty* property)
	{
		const auto* material = property ? property->material : nullptr;
		if (!material || material->GetType() != RE::BSShaderMaterial::Type::kLighting)
			return false;
		using Feature = RE::BSShaderMaterial::Feature;
		const auto feature = material->GetFeature();
		return IsLayeredTerrain(feature) || feature == Feature::kLODLand || feature == Feature::kLODLandNoise;
	}

	struct AttributeLayout
	{
		static constexpr uint32_t Missing = UINT32_MAX;
		uint32_t uv, color, landWeights;
	};

	inline AttributeLayout CaptureLayout(RE::BSGraphics::VertexDesc desc)
	{
		using V = RE::BSGraphics::Vertex;
		const uint32_t minimum = desc.HasFlag(V::VF_VERTEX) ? 16u : 0u;
		const auto offset = [&](auto flag, auto attribute) {
			if (!desc.HasFlag(flag) || desc.GetSize() < sizeof(uint32_t))
				return AttributeLayout::Missing;
			const uint32_t value = desc.GetAttributeOffset(attribute);
			return value >= minimum && value <= desc.GetSize() - sizeof(uint32_t) ? value : AttributeLayout::Missing;
		};
		const auto land = offset(V::VF_LANDDATA, V::VA_LANDDATA);
		// Admit only the packed two-UNORM4 layout at the end of the stream.
		// Unknown layouts deliberately retain the base layer instead of reading past a vertex.
		const auto packedLand = land != AttributeLayout::Missing && desc.GetSize() - land == 8u ? land : AttributeLayout::Missing;
		return { offset(V::VF_UV, V::VA_TEXCOORD0), offset(V::VF_COLORS, V::VA_COLOR), packedLand };
	}
}
