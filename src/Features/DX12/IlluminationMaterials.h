#pragma once

#include "IlluminationMaterialPolicy.h"
#include "NativeGeometryPolicy.h"
#include "RE/B/BSLightingShaderMaterialBase.h"
#include "RE/B/BSRenderPass.h"
#include "RE/N/NiSourceTexture.h"
#include "State.h"

namespace DX12
{
	/** @brief Publishes the current world draw's material through the existing permutation buffer. */
	inline void UpdateIlluminationMaterial(const RE::BSRenderPass* pass)
	{
		auto* state = globals::state;
		if (!state)
			return;
		auto& flags = state->permutationData.ExtraFeatureDescriptor;
		flags &= ~(kIlluminationIce | kIlluminationSnow | kIlluminationProjectedSnow | kIlluminationShoreWave | kIlluminationCurvedShore);
		if (!state->inWorld || state->isMapMenuOpen || state->activeReflections ||
			!pass || !pass->shader || !pass->geometry || !pass->shaderProperty)
			return;
		const auto type = pass->shader->shaderType.get();
		const bool foam = type == RE::BSShader::Type::Effect;
		if ((!foam && type != RE::BSShader::Type::Lighting) || Util::IsShadowMapPass())
			return;
		const auto* property = pass->shaderProperty;
		const auto& runtime = pass->geometry->GetGeometryRuntimeData();
		using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
		if (runtime.shaderProperty.get() != property)
			return;
		if (runtime.skinInstance) {
			const auto* parent = pass->geometry->parent;
			if (!state->enableVShaders || !state->enablePShaders || !runtime.alphaProperty || !runtime.alphaProperty->GetAlphaBlending() ||
				!parent || !parent->parent || !property->flags.any(Flag::kSkinned))
				return;
			const auto* root = parent->parent;
			const auto wave = IlluminationShoreWave(pass->geometry->name, parent->name, root->name, foam);
			if (wave && state->ShaderEnabled(RE::BSShader::Type::Lighting) && state->ShaderEnabled(RE::BSShader::Type::Effect)) {
				flags |= wave;
				state->permutationData.ShoreWaveWorldZ = root->world.translate.z;
				state->permutationData.ShoreWaveScale = root->world.scale;
			}
			return;
		}
		if (foam || !DX12Native::IsLightingProperty(property, true) ||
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
