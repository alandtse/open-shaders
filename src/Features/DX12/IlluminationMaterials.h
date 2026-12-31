#pragma once

#include "IlluminationFire.h"
#include "IlluminationMaterialLoader.h"
#include "IlluminationMaterialPolicy.h"
#include "IlluminationShore.h"
#include "NativeGeometryPolicy.h"
#include "RE/B/BSEffectShaderMaterial.h"
#include "RE/B/BSLightingShaderMaterialBase.h"
#include "RE/B/BSRenderPass.h"
#include "RE/N/NiSourceTexture.h"
#include "ShaderCache.h"
#include "State.h"
#include "Utils/Game.h"
#include "Utils/Logging.h"
#include "Utils/MathUtils.h"

namespace DX12
{
	/** @brief Keep stock water, foam and spray together if placement or shader replacement is unavailable. */
	[[nodiscard]] inline bool CanReplaceShoreWave(State& state, const RE::NiAVObject& rig)
	{
		using enum RE::BSShader::Type;
		return rig.world.scale > 0 && Util::AreFinite(rig.world.scale, rig.world.translate.z) &&
		       state.enableVShaders && state.enablePShaders && state.ShaderEnabled(Lighting) && state.ShaderEnabled(Effect) && state.ShaderEnabled(Water) &&
		       globals::shaderCache && globals::shaderCache->IsEnabled();
	}

	/** @brief Cull the old airborne spray separately from the skinned water and foam. */
	[[nodiscard]] inline bool SkipShoreSplash(const RE::BSRenderPass& pass, IlluminationShore& shore)
	{
		auto* state = globals::state;
		const auto* shape = pass.geometry;
		if (!shape || !state || !IsIlluminationWorldDraw(*state))
			return false;
		const auto* rig = IlluminationShoreSplash(shape->name, shape->parent);
		if (!rig || !CanReplaceShoreWave(*state, *rig) || !shore.Capture(*rig, IlluminationWaveRig(rig->name)))
			return false;
		static Util::OnceFlag reported;
		if (reported.First())
			logger::info("[Raytraced Illumination] Shore wave spray suppressed");
		return true;
	}

	/** @brief Select depth-tested flame emitters and translucent flame meshes for the effect shader. */
	[[nodiscard]] inline uint32_t IlluminationFlameMaterial(const RE::BSGeometry& geometry, const RE::BSShaderProperty& property)
	{
		using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
		if (!property.flags.any(Flag::kZBufferTest) ||
			property.flags.any(Flag::kDecal, Flag::kDynamicDecal, Flag::kRimLighting, Flag::kRefraction, Flag::kTempRefraction, Flag::kProjectedUV))
			return 0;
		const auto* material = property.material;
		if (!material || material->GetType() != RE::BSShaderMaterial::Type::kEffect)
			return 0;
		const auto* effect = static_cast<const RE::BSEffectShaderMaterial*>(material);
		const bool usesPalette = property.flags.any(Flag::kGrayscaleToPaletteColor, Flag::kGrayscaleToPaletteAlpha);
		if (effect->sourceTexturePath.empty() || (usesPalette && effect->greyscaleTexturePath.empty()))
			return 0;
		const auto* rig = geometry.parent ? geometry.parent->parent : nullptr;
		return IlluminationFlame(effect->sourceTexturePath, usesPalette ? std::string_view(effect->greyscaleTexturePath) : std::string_view{},
			geometry.name, rig ? std::string_view(rig->name) : std::string_view{});
	}

	/** @brief Publishes the current world draw's material through the existing permutation buffer. */
	inline void UpdateIlluminationMaterial(const RE::BSRenderPass* pass, IlluminationFire& fire, IlluminationShore& shore)
	{
		auto* state = globals::state;
		if (!state)
			return;
		auto& flags = state->permutationData.ExtraFeatureDescriptor;
		flags &= ~(kIlluminationIce | kIlluminationSnow | kIlluminationProjectedSnow | kIlluminationShoreWave | kIlluminationCurvedShore |
				   kIlluminationFire | kIlluminationCandle | kIlluminationPhysicalDraw | kIlluminationPhysicalLayerMask |
				   kIlluminationActorDraw | kIlluminationOpaqueDraw);
		if (!pass || !pass->shader || !pass->geometry || !pass->shaderProperty)
			return;
		const auto type = pass->shader->shaderType.get();
		const bool effect = type == RE::BSShader::Type::Effect;
		if ((!effect && type != RE::BSShader::Type::Lighting) || Util::IsShadowMapPass())
			return;
		const auto* property = pass->shaderProperty;
		const auto& runtime = pass->geometry->GetGeometryRuntimeData();
		using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
		if (!effect && runtime.shaderProperty.get() == property) {
			if (property->flags.any(Flag::kMultiTextureLandscape))
				flags |= IlluminationTerrainMask(pass->geometry);
			else if (IsIlluminationPhysicalDraw(pass->geometry))
				flags |= kIlluminationPhysicalDraw;
			else if (IsIlluminationWorldDraw(*state) && IsIlluminationExtendedDraw(pass->geometry))
				flags |= kIlluminationExtendedDraw;
		}
		if (!IsIlluminationWorldDraw(*state))
			return;
		if (runtime.skinInstance) {
			const auto* parent = pass->geometry->parent;
			const auto* root = parent ? parent->parent : nullptr;
			const auto wave = root ? IlluminationShoreWave(pass->geometry->name, parent->name, root->name, effect) : 0u;
			if (wave) {
				if (CanReplaceShoreWave(*state, *root) && shore.Capture(*root, wave))
					flags |= wave;
				return;
			}
			if (effect)
				return;
		}
		if (runtime.shaderProperty.get() != property)
			return;
		if (effect) {
			// The core effect setup publishes SourceAlphaBlend before this callback, excluding premultiplied layers.
			constexpr auto sourceAlphaBlend = static_cast<uint32_t>(State::ExtraShaderDescriptors::SourceAlphaBlend);
			using enum SIE::ShaderCache::EffectShaderFlags;
			constexpr auto required = uint32_t(Vc) | uint32_t(Texture);
			constexpr auto excluded = uint32_t(Skinned) | uint32_t(MsnSpuSkinned) | uint32_t(StripParticles) | uint32_t(Blood) |
			                          uint32_t(Membrane) | uint32_t(Lighting) | uint32_t(ProjectedUv) | uint32_t(MultBlend) |
			                          uint32_t(MultBlendDecal) | uint32_t(SkyObject) | uint32_t(MotionVectorsNormals);
			if (!(state->permutationData.ExtraShaderDescriptor & sourceAlphaBlend) || !state->customPixelShader ||
				(state->modifiedPixelDescriptor & (required | excluded)) != required)
				return;
			const auto flame = IlluminationFlameMaterial(*pass->geometry, *property);
			if (flame && fire.Capture(*pass, flame))
				flags |= flame;
			return;
		}
		if (!DX12Native::IsLightingProperty(property, true) || property->flags.any(Flag::kDecal, Flag::kDynamicDecal))
			return;
		// Only solid depth writers can hand their lighting to a matching camera hit.
		const auto& alpha = runtime.alphaProperty;
		const auto* lighting = static_cast<const RE::BSLightingShaderProperty*>(property);
		const auto* material = lighting->material && lighting->material->GetType() == RE::BSShaderMaterial::Type::kLighting ?
		                           static_cast<const RE::BSLightingShaderMaterialBase*>(lighting->material) : nullptr;
		if (material && material->materialAlpha >= 0.999f && lighting->alpha >= 0.999f &&
			property->flags.all(Flag::kZBufferWrite, Flag::kZBufferTest) &&
			!property->flags.any(Flag::kRefraction, Flag::kTempRefraction, Flag::kPremultAlpha, Flag::kSoftEffect,
				Flag::kScreendoorAlphaFade, Flag::kBillboard, Flag::kMenuScreen) &&
			(!alpha || (!alpha->GetAlphaBlending() && !alpha->GetAlphaTesting())))
			flags |= kIlluminationOpaqueDraw;
		if (property->flags.any(Flag::kMultiTextureLandscape, Flag::kLODLandscape))
			return;
		// Attached weapons and rigid armor can share their materials with loose world objects.
		if ((flags & kIlluminationOpaqueDraw) && (runtime.skinInstance || Util::FindSceneOwner(pass->geometry, true)))
			flags |= kIlluminationActorDraw;
		if (runtime.skinInstance || property->flags.any(Flag::kSkinned, Flag::kFace, Flag::kFaceGenRGBTint))
			return;
		if (IlluminationProjectedSnow(uint64_t(property->flags.underlying()), property->flags.any(Flag::kProjectedUV)))
			flags |= kIlluminationProjectedSnow;
		if (!material)
			return;
		const auto& texture = material->diffuseTexture;
		if (const auto* path = texture ? texture->name.c_str() : nullptr)
			flags |= IlluminationSurface(path);
	}
}
