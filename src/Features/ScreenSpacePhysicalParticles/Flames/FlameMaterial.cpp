#include "FlameMaterial.h"

#include "Features/ScreenSpacePhysicalParticles/NativeParticles/NativeParticleCurves.h"
#include "Globals.h"
#include "Utils/D3D.h"

#include <algorithm>
#include <cmath>

namespace ScreenSpacePhysicalParticles
{
	namespace
	{
		constexpr float kWhite = 1.0F;

		/** @brief The effect shader of alpha-blended sprites that take their color or opacity from a palette and are authored brighter than white; otherwise null. */
		const RE::BSEffectShaderProperty* FindFlameProperty(const RE::NiParticleSystem& a_system)
		{
			const auto& data = a_system.GetGeometryRuntimeData();
			const auto* property = data.shaderProperty.get();
			const auto* alpha = data.alphaProperty.get();
			if (!property || !alpha || property->GetRTTI() != globals::rtti::BSEffectShaderPropertyRTTI.get() ||
				!alpha->GetAlphaBlending() || alpha->GetDestBlendMode() != RE::NiAlphaProperty::AlphaFunction::kInvSrcAlpha)
				return nullptr;
			const auto* effect = static_cast<const RE::BSEffectShaderProperty*>(property);
			const auto* material = static_cast<const RE::BSEffectShaderMaterial*>(effect->material);
			if (!material || material->greyscaleTexturePath.empty())
				return nullptr;
			using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
			const auto& color = material->baseColor;
			const bool isBright = effect->flags.any(Flag::kGrayscaleToPaletteColor) ?
			                          material->baseColorScale > kWhite :
			                          effect->flags.any(Flag::kGrayscaleToPaletteAlpha) && std::max({ color.red, color.green, color.blue }) * material->baseColorScale > kWhite;
			return isBright ? effect : nullptr;
		}

		ID3D11ShaderResourceView* GetView(const RE::NiSourceTexture* a_texture)
		{
			const auto* texture = a_texture ? a_texture->rendererTexture : nullptr;
			return texture ? Util::AsReal(texture->resourceView) : nullptr;
		}

		/** @brief True when every sprite is a plain turned square. The game stretches only particles that store no rotation. */
		bool HasPlainSprites(const RE::NiParticleSystem& a_system)
		{
			const auto* data = a_system.GetParticlesRuntimeData().particleData.get();
			if (!data)
				return false;
			const auto& particles = data->GetParticlesRuntimeData();
			const bool isStretched = !particles.rotationAngles && (particles.unk88 || particles.unk89);
			return !isStretched && (!particles.subTextureOffsetsCount || (particles.subtextureOffsets && particles.textureIndices));
		}

		/** @brief True for the effects of objects placed in the world, as opposed to those of actors, spells and explosions. */
		bool BelongsToPlacedObject(const RE::NiParticleSystem& a_system)
		{
			const auto* reference = a_system.GetUserData();
			const auto* base = reference ? reference->GetBaseObject() : nullptr;
			return base && base->IsNot(RE::FormType::NPC, RE::FormType::LeveledNPC, RE::FormType::Projectile, RE::FormType::Explosion, RE::FormType::Hazard);
		}
	}

	bool FlameMaterial::Read(const RE::NiParticleSystem& a_system, FlameMaterial& a_out)
	{
		const auto* property = FindFlameProperty(a_system);
		if (!property || !HasPlainSprites(a_system) || !BelongsToPlacedObject(a_system))
			return false;
		const auto* material = static_cast<const RE::BSEffectShaderMaterial*>(property->material);
		auto* picture = GetView(material->sourceTexture.get());
		auto* palette = GetView(material->greyscaleTexture.get());
		if (!picture || !palette || !std::isfinite(material->baseColorScale) || !std::isfinite(material->softFalloffDepth))
			return false;
		using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
		a_out.picture.copy_from(picture);
		a_out.palette.copy_from(palette);
		const auto& color = material->baseColor;
		a_out.tint = { color.red, color.green, color.blue, color.alpha * property->alpha };
		a_out.colorScale = material->baseColorScale;
		if (const auto* emittance = property->emittanceColor)
			a_out.emittance = { emittance->red, emittance->green, emittance->blue };
		a_out.lightingInfluence = material->unk81 / 255.0F;
		a_out.softDepth = property->flags.any(Flag::kSoftEffect) ? material->softFalloffDepth : 0.0F;
		a_out.paletteFlags = Native::PaletteFlags(property->flags.any(Flag::kGrayscaleToPaletteColor), property->flags.any(Flag::kGrayscaleToPaletteAlpha), true);
		a_out.usesParticleColor = property->flags.any(Flag::kVertexColors);
		return true;
	}
}
