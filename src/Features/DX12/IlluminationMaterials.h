#pragma once

#include "IlluminationMaterialPolicy.h"
#include "NativeGeometryPolicy.h"
#include "RE/B/BSLightingShaderMaterialBase.h"
#include "RE/B/BSRenderPass.h"
#include "RE/N/NiSourceTexture.h"
#include "ShaderCache.h"
#include "State.h"
#include "Utils/Logging.h"
#include "Utils/MathUtils.h"

namespace DX12
{
	/** @brief Keep stock water, foam and spray together if placement or shader replacement is unavailable. */
	[[nodiscard]] inline bool CanReplaceShoreWave(State& state, const RE::NiAVObject& rig)
	{
		using enum RE::BSShader::Type;
		return rig.world.scale > 0 && Util::AreFinite(rig.world.scale, rig.world.translate.z) &&
		       state.enableVShaders && state.enablePShaders && state.ShaderEnabled(Lighting) && state.ShaderEnabled(Effect) &&
		       globals::shaderCache && globals::shaderCache->IsEnabled();
	}

	/** @brief Cull the old airborne spray separately from the skinned water and foam. */
	[[nodiscard]] inline bool SkipShoreSplash(const RE::BSRenderPass& pass)
	{
		auto* state = globals::state;
		const auto* shape = pass.geometry;
		if (!shape || !state || !IsIlluminationWorldDraw(*state))
			return false;
		const auto* rig = IlluminationShoreSplash(shape->name, shape->parent);
		if (!rig || !CanReplaceShoreWave(*state, *rig))
			return false;
		static Util::OnceFlag reported;
		if (reported.First())
			logger::info("[Raytraced Illumination] Shore wave spray suppressed");
		return true;
	}

	/** @brief Publishes the current world draw's material through the existing permutation buffer. */
	inline void UpdateIlluminationMaterial(const RE::BSRenderPass* pass)
	{
		auto* state = globals::state;
		if (!state)
			return;
		auto& flags = state->permutationData.ExtraFeatureDescriptor;
		flags &= ~(kIlluminationIce | kIlluminationSnow | kIlluminationProjectedSnow | kIlluminationShoreWave | kIlluminationCurvedShore);
		if (!IsIlluminationWorldDraw(*state) || !pass || !pass->shader || !pass->geometry || !pass->shaderProperty)
			return;
		const auto type = pass->shader->shaderType.get();
		const bool foam = type == RE::BSShader::Type::Effect;
		if ((!foam && type != RE::BSShader::Type::Lighting) || Util::IsShadowMapPass())
			return;
		const auto* property = pass->shaderProperty;
		const auto& runtime = pass->geometry->GetGeometryRuntimeData();
		using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
		if (runtime.skinInstance) {
			const auto* parent = pass->geometry->parent;
			if (!parent || !parent->parent)
				return;
			const auto* root = parent->parent;
			const auto wave = IlluminationShoreWave(pass->geometry->name, parent->name, root->name, foam);
			if (!wave || !CanReplaceShoreWave(*state, *root))
				return;
			flags |= wave;
			state->permutationData.ShoreWaveWorldZ = root->world.translate.z;
			state->permutationData.ShoreWaveScale = root->world.scale;
			static Util::OnceFlag waterSeen, foamSeen;
			if ((foam ? foamSeen : waterSeen).First())
				logger::info("[Raytraced Illumination] Shore wave {} on {} (scale {}, Z {})",
					foam ? "foam replaced" : "surface selected", root->name.c_str(), root->world.scale, root->world.translate.z);
			return;
		}
		if (foam || runtime.shaderProperty.get() != property || !DX12Native::IsLightingProperty(property, true) ||
			property->flags.any(Flag::kMultiTextureLandscape, Flag::kLODLandscape, Flag::kDecal, Flag::kDynamicDecal, Flag::kSkinned, Flag::kFace, Flag::kFaceGenRGBTint))
			return;
		if (IlluminationProjectedSnow(uint64_t(property->flags.underlying()), property->flags.any(Flag::kProjectedUV)))
			flags |= kIlluminationProjectedSnow;
		const auto* material = property->material;
		if (!material || material->GetType() != RE::BSShaderMaterial::Type::kLighting)
			return;
		const auto& texture = static_cast<const RE::BSLightingShaderMaterialBase*>(material)->diffuseTexture;
		if (const auto* path = texture ? texture->name.c_str() : nullptr)
			flags |= IlluminationSurface(path);
	}
}
