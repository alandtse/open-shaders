#pragma once

#include "IlluminationMaterialPolicy.h"
#include "NativeGeometryPolicy.h"
#include "RE/B/BSLightingShaderMaterialBase.h"
#include "RE/B/BSRenderPass.h"
#include "RE/N/NiSourceTexture.h"
#include "State.h"

namespace DX12
{
	/** @brief Publishes only the current world draw's winter material through the existing permutation buffer. */
	inline void UpdateIlluminationMaterial(const RE::BSRenderPass* pass)
	{
		auto* state = globals::state;
		if (!state)
			return;
		auto& flags = state->permutationData.ExtraFeatureDescriptor;
		flags &= ~(kIlluminationIce | kIlluminationSnow | kIlluminationProjectedSnow);
		if (!state->inWorld || state->isMapMenuOpen || state->activeReflections ||
			!pass || !pass->shader || pass->shader->shaderType.get() != RE::BSShader::Type::Lighting ||
			!pass->geometry || !pass->shaderProperty || Util::IsShadowMapPass())
			return;
		const auto* property = pass->shaderProperty;
		const auto& runtime = pass->geometry->GetGeometryRuntimeData();
		using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
		if (runtime.shaderProperty.get() != property || runtime.skinInstance || !DX12Native::IsLightingProperty(property, true) ||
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
