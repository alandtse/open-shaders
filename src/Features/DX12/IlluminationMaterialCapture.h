#pragma once

#include "Globals.h"
#include "IlluminationCapture.h"
#include "IlluminationCoverage.h"
#include "IlluminationMaterialLoader.h"
#include "IlluminationMaterialPolicy.h"
#include "IlluminationTerrain.h"
#include "RE/B/BSLightingShaderMaterialBase.h"
#include "RE/B/BSLightingShaderMaterialEnvmap.h"
#include "RE/B/BSLightingShaderMaterialFacegenTint.h"
#include "RE/B/BSLightingShaderMaterialGlowmap.h"
#include "RE/B/BSLightingShaderMaterialHairTint.h"
#include "RE/B/BSLightingShaderMaterialLODLandscape.h"
#include "RE/B/BSLightingShaderMaterialLandscape.h"
#include "RE/B/BSLightingShaderMaterialParallax.h"
#include "RE/B/BSLightingShaderMaterialParallaxOcc.h"
#include "RE/B/BSLightingShaderProperty.h"
#include "RE/B/BSTextureSet.h"
#include "RE/N/NiAlphaProperty.h"
#include "RE/N/NiSourceTexture.h"

namespace DX12
{
	/** @brief Resolve the UV transform that the engine currently exposes to shaders. */
	[[nodiscard]] inline uint32_t IlluminationUVBuffer()
	{
		const auto* state = globals::game::smState;
		return state && state->textureTransformCurrentBuffer == 1 ? 1u : 0u;
	}

	[[nodiscard]] inline const RE::BSLightingShaderProperty* IlluminationEmitter(const RE::BSShaderProperty* property)
	{
		if (!property || property->flags.none(RE::BSShaderProperty::EShaderPropertyFlag::kOwnEmit))
			return nullptr;
		const auto vtable = *reinterpret_cast<const uintptr_t*>(property);
		if (vtable == RE::VTABLE_BSLightingShaderProperty[0].address() || vtable == RE::VTABLE_BSGrassShaderProperty[0].address())
			return static_cast<const RE::BSLightingShaderProperty*>(property);
		return nullptr;
	}

	struct IlluminationLegacyInput
	{
		uint32_t flag = 0;
		const RE::NiSourceTexture* texture = nullptr;
		float environmentScale = 0.f;
	};

	/** @brief Snapshot the live slot when vanilla has released its texture set. */
	[[nodiscard]] inline IlluminationLegacyInput IlluminationLegacySlot(const RE::BSLightingShaderMaterialBase& lighting)
	{
		using Feature = RE::BSShaderMaterial::Feature;
		const auto feature = lighting.GetFeature();
		const auto vtable = *reinterpret_cast<const uintptr_t*>(&lighting);
		if (feature == Feature::kEnvironmentMap && vtable == RE::VTABLE_BSLightingShaderMaterialEnvmap[0].address()) {
			const auto& env = static_cast<const RE::BSLightingShaderMaterialEnvmap&>(lighting);
			return { DX12Native::kPhysicalComplex, env.envMaskTexture.get(), env.envMapScale };
		}
		if (feature == Feature::kParallax && vtable == RE::VTABLE_BSLightingShaderMaterialParallax[0].address())
			return { DX12Native::kPhysicalParallax, static_cast<const RE::BSLightingShaderMaterialParallax&>(lighting).heightTexture.get() };
		if (feature == Feature::kParallaxOcc && vtable == RE::VTABLE_BSLightingShaderMaterialParallaxOcc[0].address())
			return { DX12Native::kPhysicalParallax, static_cast<const RE::BSLightingShaderMaterialParallaxOcc&>(lighting).heightTexture.get() };
		return {};
	}

	/** @brief Detect animated transforms and in-place material edits without retaining any scene objects. */
	[[nodiscard]] inline uint64_t IlluminationMaterialRevision(const RE::BSShaderProperty* property)
	{
		if (!property || !property->material || property->material->GetType() != RE::BSShaderMaterial::Type::kLighting)
			return 0;
		const auto& lighting = *static_cast<const RE::BSLightingShaderMaterialBase*>(property->material);
		const auto buffer = IlluminationUVBuffer();
		const auto pair = [](float x, float y) { return std::bit_cast<uint64_t>(std::array{ x, y }); };
		const auto* emissive = IlluminationEmitter(property);
		const auto* color = emissive ? emissive->emissiveColor : nullptr;
		const auto legacy = IlluminationLegacySlot(lighting);
		const std::array<uint64_t, 14> fields{
			reinterpret_cast<uintptr_t>(legacy.texture), uint64_t(legacy.flag) << 32 | std::bit_cast<uint32_t>(legacy.environmentScale),
			reinterpret_cast<uintptr_t>(lighting.textureSet.get()), reinterpret_cast<uintptr_t>(lighting.diffuseTexture.get()),
			reinterpret_cast<uintptr_t>(lighting.normalTexture.get()), uint64_t(property->flags.underlying()),
			pair(lighting.texCoordOffset[buffer].x, lighting.texCoordOffset[buffer].y),
			pair(lighting.texCoordScale[buffer].x, lighting.texCoordScale[buffer].y),
			pair(lighting.specularColorScale, lighting.specularPower), pair(lighting.materialAlpha, lighting.rimLightPower),
			pair(lighting.specularColor.red, lighting.specularColor.green), pair(lighting.specularColor.blue, lighting.subSurfaceLightRolloff),
			color ? pair(color->red, color->green) : 0, color ? pair(color->blue, emissive->emissiveMult) : 0
		};
		return Util::ContentHash::HashBytes(fields.data(), sizeof(fields)).low ^ uint32_t(lighting.textureClampMode);
	}

	/** @brief Match each vanilla terrain layer to an unambiguous land texture set. */
	inline void CaptureIlluminationLandscape(IlluminationSource& source, const RE::BSLightingShaderMaterialBase& lighting,
		uint32_t weightOffset, const RE::BSGeometry* geometry)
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
			CaptureIlluminationLayer(source.material, nullptr);
			return;
		}
		if (vtable != RE::VTABLE_BSLightingShaderMaterialLandscape[0].address())
			return;
		auto landscape = std::make_shared<IlluminationLandscape>();
		const auto& diffuse = static_cast<const RE::BSLightingShaderMaterialLandscape&>(lighting).landscapeDiffuseTexture;
		const auto sets = IlluminationTerrainLayers(geometry, landscape->weights);
		auto layers = std::make_shared<IlluminationLayers>();
		for (size_t layer = 0; layer < layers->size(); ++layer) {
			auto& part = (*layers)[layer];
			if (!layer)
				part.path = source.material.path;
			else if (layer <= std::size(diffuse))
				part.path = texturePath(diffuse[layer - 1]);
			part.responseScales = source.material.responseScales;
			CaptureIlluminationLayer(part, sets[layer]);
		}
		landscape->layers = std::move(layers);
		if (landscape->weights)
			landscape->sampleWeights = &IlluminationVertexWeights;
		landscape->weightOffset = weightOffset;
		source.landscape = std::move(landscape);
	}

	/** @brief Retains tree probes from the live model so all trunk and leaf pieces bend together. */
	[[nodiscard]] std::shared_ptr<const VegetationMotion> CaptureTreeMotion(const RE::BSGeometry* geometry);

	/** @brief Finds the texture that limits emission to the glowing parts of a surface. */
	inline void CaptureGlowMap(IlluminationPart& part, const RE::BSLightingShaderMaterialBase& lighting, RE::BSTextureSet* textures)
	{
		constexpr auto kGlowTexture = static_cast<RE::BSTextureSet::Texture>(2);
		const auto read = [&](const char* path) {
			part.glowPath = path ? Util::NormalizeTexturePath(path) : std::string{};
			if (!Util::IsValidTexturePath(part.glowPath))
				part.glowPath.clear();
		};
		if (*reinterpret_cast<const uintptr_t*>(&lighting) != RE::VTABLE_BSLightingShaderMaterialGlowmap[0].address())
			return;
		const auto& glow = static_cast<const RE::BSLightingShaderMaterialGlowmap&>(lighting).glowTexture;
		read(glow ? glow->name.c_str() : nullptr);
		if (part.glowPath.empty() && textures)
			read(textures->GetTexturePath(kGlowTexture));
	}

	/** @brief Copies diffuse parameters once from a live lighting surface, without retaining game resources. */
	[[nodiscard]] inline IlluminationSource CaptureIlluminationSource(const RE::BSShaderProperty* property, RE::BSGraphics::VertexDesc desc,
		const RE::NiAlphaProperty* cutout = nullptr, const RE::BSGeometry* geometry = nullptr,
		const IlluminationPlacement* placement = nullptr, uint32_t ordinal = 0)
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
		// Hold one snapshot across all slots. A malformed NIF link can point at an unrelated NiObject.
		const bool terrain = IlluminationTerrain::IsTerrain(property);
		const bool needSet = !terrain || !Util::IsValidTexturePath(part.path);
		const auto linked = needSet ? lighting.GetTextureSet() : nullptr;
		auto* textures = linked ? netimmerse_cast<RE::BSTextureSet*>(static_cast<RE::NiObject*>(linked.get())) : nullptr;
		if (!Util::IsValidTexturePath(part.path)) {
			part.path.clear();
			if (textures) {
				if (const auto* authored = textures->GetTexturePath(static_cast<RE::BSTextureSet::Texture>(0))) {
					auto path = Util::NormalizeTexturePath(authored);
					if (Util::IsValidTexturePath(path))
						part.path = std::move(path);
				}
			}
		}
		const auto buffer = IlluminationUVBuffer();
		source.scale = float2{ lighting.texCoordScale[buffer].x, lighting.texCoordScale[buffer].y };
		source.offset = float2{ lighting.texCoordOffset[buffer].x, lighting.texCoordOffset[buffer].y };
		using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
		using Feature = RE::BSShaderMaterial::Feature;
		const auto feature = lighting.GetFeature();
		const bool marked = property->flags.any(Flag::kVertexLighting) && feature == Feature::kDefault;
		constexpr float kDielectric = 0.04f;
		if (terrain) {
			part.responseScales = PackHitUV(float2{ 1.f, kDielectric });
			CaptureIlluminationLandscape(source, lighting, layout.landWeights, geometry);
		}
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
			part.flags |= TranslucentSurface(marked || feature == Feature::kEnvironmentMap || property->flags.any(Flag::kEnvMap));
			part.alphaCutoff = TranslucentOpacity(lighting.materialAlpha);
		}
		if (const auto* shader = terrain ? nullptr : IlluminationEmitter(property)) {
			if (const auto* color = shader->emissiveColor) {
				const auto channel = [&](float value) {
					constexpr float kMaxHalf = 65504.f;
					const float radiance = value * shader->emissiveMult;
					return std::isfinite(radiance) ? std::clamp(radiance, 0.f, kMaxHalf) : 0.f;
				};
				part.emission = float3{ channel(color->red), channel(color->green), channel(color->blue) };
				CaptureGlowMap(part, lighting, textures);
			}
		}
		if (!terrain) {
			CapturePhysicalMaterial(part, *property, lighting, textures, geometry, placement, ordinal);
			if (part.physical && (part.physical->params.flags & (DX12Native::kPhysicalVertexColor | DX12Native::kPhysicalVertexAlpha)))
				source.colorOffset = layout.color;
		}
		return source;
	}
}
