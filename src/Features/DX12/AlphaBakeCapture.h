#pragma once
#include "AlphaBakeData.h"
#include "RE/B/BSLightingShaderMaterialBase.h"
#include "RE/B/BSTextureSet.h"
#include "RE/N/NiAlphaProperty.h"
#include "RE/N/NiSourceTexture.h"
#include "RE/V/VertexDesc.h"
#include "Utils/StringUtils.h"
#include <cmath>
#include <optional>

namespace DX12
{
	/** @brief Captures alpha-test material parameters for a drawn geometry when baking is possible. */
	inline std::optional<AlphaBakeMaterial> CaptureAlphaBakeMaterial(const RE::NiAlphaProperty& alpha,
		const RE::BSLightingShaderMaterialBase& material, RE::BSGraphics::VertexDesc desc)
	{
		using Vertex = RE::BSGraphics::Vertex;
		if (!alpha.GetAlphaTesting() || !desc.HasFlag(Vertex::VF_UV))
			return std::nullopt;
		AlphaBakeMaterial result;
		if (const auto textures = material.GetTextureSet(); textures) {
			if (const auto* path = textures->GetTexturePath(static_cast<RE::BSTextureSet::Texture>(0)))
				result.path = path;
		}
		if (result.path.empty() && material.diffuseTexture)
			result.path = material.diffuseTexture->name.c_str();
		result.path = Util::ToGameAssetPath(result.path);
		if (result.path.starts_with("data\\"))
			result.path.erase(0, 5);
		if (result.path.empty() || result.path.find("..") != std::string::npos ||
			result.path.find(':') != std::string::npos || result.path.front() == '\\')
			return std::nullopt;
		const std::string texturePrefix = std::string(Util::kTextureFolder) + '\\';
		if (!result.path.starts_with(texturePrefix))
			result.path.insert(0, texturePrefix);
		result.scaleU = material.texCoordScale[0].x;
		result.scaleV = material.texCoordScale[0].y;
		result.offsetU = material.texCoordOffset[0].x;
		result.offsetV = material.texCoordOffset[0].y;
		result.materialAlpha = material.materialAlpha;
		result.threshold = float(alpha.alphaThreshold) / 255.0f;
		// Lighting.hlsl uses alpha >= AlphaTestRefRS; blending above the cutoff is approximated as opaque.
		result.comparison = 6u;
		result.clampMode = uint32_t(material.textureClampMode) & 3u;
		result.uvOffset = desc.GetAttributeOffset(Vertex::VA_TEXCOORD0);
		result.colorOffset = desc.GetAttributeOffset(Vertex::VA_COLOR);
		result.vertexAlpha = desc.HasFlag(Vertex::VF_COLORS);
		if (!std::isfinite(result.scaleU) || !std::isfinite(result.scaleV) || !std::isfinite(result.offsetU) ||
			!std::isfinite(result.offsetV) || !std::isfinite(result.materialAlpha) || result.materialAlpha < 0 ||
			desc.GetSize() < 4u || result.uvOffset > desc.GetSize() - 4u ||
			(result.vertexAlpha && result.colorOffset > desc.GetSize() - 4u))
			return std::nullopt;
		return result;
	}
}
