#include "FlameMaterial.h"

#include "Features/ScreenSpacePhysicalParticles/NativeParticles/NativeParticleCurves.h"
#include "Globals.h"
#include "Utils/D3D.h"
#include "Utils/StringUtils.h"

#include <algorithm>
#include <cmath>
#include <optional>

namespace ScreenSpacePhysicalParticles
{
	namespace
	{
		constexpr float kWhite = 1.0F;

		bool IsAdditive(const RE::NiAlphaProperty& a_alpha)
		{
			return a_alpha.GetDestBlendMode() == RE::NiAlphaProperty::AlphaFunction::kOne;
		}

		/** @brief True when the texture is named as fire, for sprites that nothing else tells from other glowing effects. */
		bool IsNamedAsFire(const RE::BSEffectShaderMaterial& a_material)
		{
			const auto path = Util::ToLowerAscii(a_material.sourceTexturePath.c_str());
			return path.contains("fire") || path.contains("flame");
		}

		/**
		 * @brief The effect shader of sprites that glow like flames; otherwise null.
		 *
		 * Alpha-blended ones take their color or opacity from a palette and are authored brighter than white. Additive ones, as on
		 * carried torches, are often authored as plain white, so they need a color palette and a texture named as fire.
		 */
		const RE::BSEffectShaderProperty* FindFlameProperty(const RE::NiParticleSystem& a_system)
		{
			const auto& data = a_system.GetGeometryRuntimeData();
			const auto* property = data.shaderProperty.get();
			const auto* alpha = data.alphaProperty.get();
			if (!property || !alpha || property->GetRTTI() != globals::rtti::BSEffectShaderPropertyRTTI.get() ||
				!alpha->GetAlphaBlending() || !(IsAdditive(*alpha) || alpha->GetDestBlendMode() == RE::NiAlphaProperty::AlphaFunction::kInvSrcAlpha))
				return nullptr;
			const auto* effect = static_cast<const RE::BSEffectShaderProperty*>(property);
			const auto* material = static_cast<const RE::BSEffectShaderMaterial*>(effect->material);
			if (!material || material->greyscaleTexturePath.empty())
				return nullptr;
			using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
			const bool hasColorPalette = effect->flags.any(Flag::kGrayscaleToPaletteColor);
			if (IsAdditive(*alpha))
				return hasColorPalette && IsNamedAsFire(*material) ? effect : nullptr;
			const auto& color = material->baseColor;
			const bool isBright = hasColorPalette ?
			                          material->baseColorScale > kWhite :
			                          effect->flags.any(Flag::kGrayscaleToPaletteAlpha) && std::max({ color.red, color.green, color.blue }) * material->baseColorScale > kWhite;
			return isBright ? effect : nullptr;
		}

		ID3D11ShaderResourceView* GetView(const RE::NiSourceTexture* a_texture)
		{
			const auto* texture = a_texture ? a_texture->rendererTexture : nullptr;
			return texture ? Util::AsReal(texture->resourceView) : nullptr;
		}

		/** @brief The stretch of the sprites; nullopt when they cannot be drawn as cards. */
		std::optional<SpriteStretch> ReadSprites(const RE::NiParticleSystem& a_system)
		{
			const auto* data = a_system.GetParticlesRuntimeData().particleData.get();
			if (!data)
				return std::nullopt;
			const auto& particles = data->GetParticlesRuntimeData();
			if (particles.subTextureOffsetsCount && !(particles.subtextureOffsets && particles.textureIndices))
				return std::nullopt;
			return ReadSpriteStretch(*data, a_system.world.scale);
		}

		enum class Owner
		{
			kOther,  // actors, spells, explosions
			kPlacedObject,
			kTorchHand,  // an item carried where torches are held
			kShared      // one system for all copies of an effect, as for the flames of wall torches
		};

		/** @brief What the system belongs to. First-person models outside VR are kOther, because the game draws them apart from the world. */
		Owner FindOwner(const RE::NiParticleSystem& a_system)
		{
			static const RE::BSFixedString torchNode{ "SHIELD" };
			const auto* player = globals::game::player;
			const auto* firstPerson = player && !globals::game::isVR ? player->Get3D(true) : nullptr;
			bool isInTorchHand = false;
			for (const RE::NiAVObject* node = a_system.parent; node; node = node->parent) {
				if (std::string_view(node->GetRTTI()->GetName()) == "BSMasterParticleSystem")
					return Owner::kShared;
				if (node == firstPerson)
					return Owner::kOther;
				isInTorchHand |= node->name == torchNode;
			}
			const auto* reference = a_system.GetUserData();
			const auto* base = reference ? reference->GetBaseObject() : nullptr;
			if (!base || base->Is(RE::FormType::Projectile, RE::FormType::Explosion, RE::FormType::Hazard))
				return Owner::kOther;
			if (base->Is(RE::FormType::NPC, RE::FormType::LeveledNPC))
				return isInTorchHand ? Owner::kTorchHand : Owner::kOther;
			return Owner::kPlacedObject;
		}

		/** @brief True for flames that burn in one place or on a torch. Spells share systems too, and those are additive or not named as fire. */
		bool IsStandingFlame(const RE::NiParticleSystem& a_system, const RE::BSEffectShaderProperty& a_property)
		{
			const auto owner = FindOwner(a_system);
			if (owner != Owner::kShared)
				return owner != Owner::kOther;
			return !IsAdditive(*a_system.GetGeometryRuntimeData().alphaProperty) && IsNamedAsFire(*static_cast<const RE::BSEffectShaderMaterial*>(a_property.material));
		}
	}

	bool FlameMaterial::Read(const RE::NiParticleSystem& a_system, FlameMaterial& a_out)
	{
		const auto* property = FindFlameProperty(a_system);
		if (!property || !IsStandingFlame(a_system, *property))
			return false;
		const auto stretch = ReadSprites(a_system);
		if (!stretch)
			return false;
		const auto* material = static_cast<const RE::BSEffectShaderMaterial*>(property->material);
		auto* picture = GetView(material->sourceTexture.get());
		auto* palette = GetView(material->greyscaleTexture.get());
		if (!picture || !palette || !std::isfinite(material->baseColorScale) || !std::isfinite(material->softFalloffDepth))
			return false;
		using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
		a_out.stretch = *stretch;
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
		a_out.isAdditive = IsAdditive(*a_system.GetGeometryRuntimeData().alphaProperty);
		return true;
	}
}
