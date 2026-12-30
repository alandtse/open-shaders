#pragma once

#include "Globals.h"
#include "IlluminationCapture.h"
#include "IlluminationCoverage.h"
#include "IlluminationMaterialPolicy.h"
#include "IlluminationTerrain.h"
#include "RE/B/BSLightingShaderMaterialBase.h"
#include "RE/B/BSLightingShaderMaterialFacegenTint.h"
#include "RE/B/BSLightingShaderMaterialGlowmap.h"
#include "RE/B/BSLightingShaderMaterialHairTint.h"
#include "RE/B/BSLightingShaderMaterialLODLandscape.h"
#include "RE/B/BSLightingShaderMaterialLandscape.h"
#include "RE/B/BSLightingShaderProperty.h"
#include "RE/B/BSTextureSet.h"
#include "RE/N/NiAlphaProperty.h"
#include "RE/N/NiSourceTexture.h"
#include "TruePBR/BSLightingShaderMaterialPBR.h"
#include "TruePBR/BSLightingShaderMaterialPBRLandscape.h"

namespace DX12
{
	/** @brief Collect only terrain diffuse paths. TruePBR and vanilla report the same material feature. */
	inline void CaptureIlluminationLandscape(IlluminationSource& source, const RE::BSLightingShaderMaterialBase& lighting,
		uint32_t weightOffset)
	{
		const auto texturePath = [](const auto& texture) {
			const auto* name = texture ? texture->name.c_str() : nullptr;
			auto path = name ? Util::NormalizeTexturePath(name) : std::string{};
			return Util::IsValidTexturePath(path) ? path : std::string{};
		};
		const auto vtable = *reinterpret_cast<const uintptr_t*>(&lighting);
		if (!IlluminationTerrain::IsLayeredTerrain(lighting.GetFeature())) {
			if (source.material.path.empty() && vtable == RE::VTABLE_BSLightingShaderMaterialLODLandscape[0].address())
				source.material.path = texturePath(static_cast<const RE::BSLightingShaderMaterialLODLandscape&>(lighting).parentDiffuseTexture);
			return;
		}
		auto landscape = std::make_shared<IlluminationLandscape>();
		auto& paths = landscape->paths;
		if (globals::features::truePBR.loaded && IsMaterialOfType<BSLightingShaderMaterialPBRLandscape>(&lighting)) {
			const auto& layers = static_cast<const BSLightingShaderMaterialPBRLandscape&>(lighting).landscapeBaseColorTextures;
			for (size_t layer = 0; layer < paths.size(); ++layer)
				paths[layer] = texturePath(layers[layer]);
		} else if (vtable == RE::VTABLE_BSLightingShaderMaterialLandscape[0].address()) {
			const auto& layers = static_cast<const RE::BSLightingShaderMaterialLandscape&>(lighting).landscapeDiffuseTexture;
			paths.front() = source.material.path;
			for (size_t layer = 1; layer < paths.size(); ++layer)
				paths[layer] = texturePath(layers[layer - 1]);
		} else {
			return;
		}
		landscape->weightOffset = weightOffset;
		source.landscape = std::move(landscape);
	}

	/** @brief Retains tree probes from the live model so all trunk and leaf pieces bend together. */
	[[nodiscard]] std::shared_ptr<const VegetationMotion> CaptureTreeMotion(const RE::BSGeometry* geometry);

	/** @brief Finds the texture that limits emission to the glowing parts of a surface. */
	inline void CaptureGlowMap(IlluminationPart& part, const RE::BSLightingShaderMaterialBase& lighting)
	{
		constexpr auto kGlowTexture = static_cast<RE::BSTextureSet::Texture>(2);
		const auto read = [&](const char* path) {
			part.glowPath = path ? Util::NormalizeTexturePath(path) : std::string{};
			if (!Util::IsValidTexturePath(part.glowPath))
				part.glowPath.clear();
		};
		if (globals::features::truePBR.loaded && IsMaterialOfType<BSLightingShaderMaterialPBR>(&lighting)) {
			const auto& glow = static_cast<const BSLightingShaderMaterialPBR&>(lighting).emissiveTexture;
			part.flags |= kIlluminationSelfLit;
			read(glow ? glow->name.c_str() : nullptr);
			// TruePBR shows no emission without its map.
			if (part.glowPath.empty())
				part.emission = {};
			return;
		}
		if (*reinterpret_cast<const uintptr_t*>(&lighting) != RE::VTABLE_BSLightingShaderMaterialGlowmap[0].address())
			return;
		const auto& glow = static_cast<const RE::BSLightingShaderMaterialGlowmap&>(lighting).glowTexture;
		read(glow ? glow->name.c_str() : nullptr);
		if (const auto textures = part.glowPath.empty() ? lighting.GetTextureSet() : nullptr)
			read(textures->GetTexturePath(kGlowTexture));
	}

	/** @brief Copies diffuse parameters once from a live lighting surface, without retaining game resources. */
	[[nodiscard]] inline IlluminationSource CaptureIlluminationSource(const RE::BSShaderProperty* property, RE::BSGraphics::VertexDesc desc,
		const RE::NiAlphaProperty* cutout = nullptr, const RE::BSGeometry* geometry = nullptr)
	{
		IlluminationSource source;
		if (geometry)
			source.motion = CaptureTreeMotion(geometry);
		const bool translucent = cutout && cutout->GetAlphaBlending() && !cutout->GetAlphaTesting() && !IlluminationTerrain::IsTerrain(property);
		if (cutout && (!cutout->GetAlphaTesting() || IlluminationTerrain::IsTerrain(property)))
			cutout = nullptr;
		if (cutout)
			source.material.alphaCutoff = 1;  // A missing material or UV must still reject the card.
		if (translucent)
			source.material.flags = TranslucentSurface(false);
		const auto layout = IlluminationTerrain::CaptureLayout(desc);
		source.uvOffset = layout.uv;
		if (!property || !property->material || property->material->GetType() != RE::BSShaderMaterial::Type::kLighting)
			return source;
		const auto& lighting = *static_cast<const RE::BSLightingShaderMaterialBase*>(property->material);
		auto& part = source.material;
		if (cutout) {
			const auto comparison = RE::NiAlphaProperty::TestFunction((cutout->alphaFlags >> 10u) & 7u);
			part.alphaCutoff = DX12Native::IlluminationAlphaCutoff(cutout->alphaThreshold, lighting.materialAlpha,
				comparison == RE::NiAlphaProperty::TestFunction::kGreater);
		}
		if (const auto* path = lighting.diffuseTexture ? lighting.diffuseTexture->name.c_str() : nullptr)
			part.path = Util::NormalizeTexturePath(path);
		if (!Util::IsValidTexturePath(part.path)) {
			part.path.clear();
			if (const auto textures = lighting.GetTextureSet(); textures) {
				if (const auto* authored = textures->GetTexturePath(static_cast<RE::BSTextureSet::Texture>(0))) {
					auto path = Util::NormalizeTexturePath(authored);
					if (Util::IsValidTexturePath(path))
						part.path = std::move(path);
				}
			}
		}
		source.scale = float2{ lighting.texCoordScale[0].x, lighting.texCoordScale[0].y };
		source.offset = float2{ lighting.texCoordOffset[0].x, lighting.texCoordOffset[0].y };
		using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
		using Feature = RE::BSShaderMaterial::Feature;
		const auto feature = lighting.GetFeature();
		if (IlluminationTerrain::IsTerrain(property))
			CaptureIlluminationLandscape(source, lighting, layout.landWeights);
		const auto tint = [](const auto& color) {
			const auto channel = [](float value) { return std::isfinite(value) ? std::clamp(value, 0.f, 1.f) : 1.f; };
			return float3{ channel(color.red), channel(color.green), channel(color.blue) };
		};
		if (feature == Feature::kFaceGenRGBTint)
			part.tint = tint(static_cast<const RE::BSLightingShaderMaterialFacegenTint&>(lighting).tintColor);
		else if (feature == Feature::kHairTint)
			part.tint = tint(static_cast<const RE::BSLightingShaderMaterialHairTint&>(lighting).tintColor);
		if (!property->flags.any(Flag::kSkinned, Flag::kFace, Flag::kFaceGenRGBTint, Flag::kMenuScreen)) {
			part.flags = IlluminationSurface(part.path);
			if (IlluminationProjectedSnow(uint64_t(property->flags.underlying()), property->flags.any(Flag::kProjectedUV)))
				part.flags |= kIlluminationProjectedSnow;
		}
		if (translucent) {
			const bool pbrGlass = globals::features::truePBR.loaded && IsMaterialOfType<BSLightingShaderMaterialPBR>(&lighting);
			part.flags |= TranslucentSurface(pbrGlass || feature == Feature::kEnvironmentMap || property->flags.any(Flag::kEnvMap));
			part.alphaCutoff = TranslucentOpacity(lighting.materialAlpha);
		}
		if (property->flags.any(Flag::kOwnEmit) && !IlluminationTerrain::IsTerrain(property) && *reinterpret_cast<const uintptr_t*>(property) == RE::VTABLE_BSLightingShaderProperty[0].address()) {
			const auto* shader = static_cast<const RE::BSLightingShaderProperty*>(property);
			if (const auto* color = shader->emissiveColor) {
				const auto channel = [&](float value) {
					constexpr float kMaxHalf = 65504.f;
					const float radiance = value * shader->emissiveMult;
					return std::isfinite(radiance) ? std::clamp(radiance, 0.f, kMaxHalf) : 0.f;
				};
				part.emission = float3{ channel(color->red), channel(color->green), channel(color->blue) };
				CaptureGlowMap(part, lighting);
			}
		}
		return source;
	}
}
