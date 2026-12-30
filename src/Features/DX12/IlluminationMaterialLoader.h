#pragma once

#include "TruePBR.h"

#include <memory>
#include <string>
#include <unordered_map>

namespace DX12
{
	struct IlluminationPart;
	struct IlluminationPlacement;

	/** @brief Snapshot per-object texture swaps and projections for unattached statics. */
	[[nodiscard]] std::shared_ptr<const IlluminationPlacement> CaptureIlluminationPlacement(const RE::TESObjectSTAT& object, const std::string& path);
	[[nodiscard]] const std::string& IlluminationPlacementKey(const IlluminationPlacement& placement);

	/** @brief Install the lightweight NIF reader only for an active Illumination session. */
	void InstallIlluminationMaterials();

	/** @brief Allocate a temporary material whose authored NIF fields survive engine interning. */
	[[nodiscard]] RE::BSLightingShaderMaterialBase* MakeIlluminationMaterial(uint64_t flags, bool layered);

	/** @brief Retain authored grass attributes on the generated material without binding auxiliary textures. */
	void CopyIlluminationGrass(RE::BSLightingShaderProperty* lightingProperty, RE::BSLightingShaderProperty* grassProperty);

	/** @brief Tag this instance with the form ID of its decal or directional material. */
	void TagIlluminationDecal(RE::BSGeometry* geometry, RE::BGSTextureSet* set);
	void TagIlluminationProjection(RE::NiAVObject* root, RE::BGSMaterialObject* object);

	/** @brief Read authoring definitions using the shared file reader and JSON types. */
	void ReadIlluminationDefinitions(std::unordered_map<std::string, TruePBR::PBRTextureSetData>& sets,
		std::unordered_map<std::string, TruePBR::PBRMaterialObjectData>& projections);

	/** @brief Publish immutable material metadata after plugins load. */
	void IndexIlluminationLandMaterials();
	[[nodiscard]] bool IlluminationMaterialsReady();
	[[nodiscard]] const TruePBR::PBRTextureSetData* IlluminationTextureSet(const RE::BGSTextureSet* set);
	[[nodiscard]] bool IsIlluminationPhysicalDraw(const RE::BSGeometry* geometry);
	/** @brief True for opaque legacy draws with a height or environment mask available to native shading. */
	[[nodiscard]] bool IsIlluminationExtendedDraw(const RE::BSGeometry* geometry);

	/** @brief Capture one resolved land layer, falling back only when the diffuse lookup is unambiguous. */
	void CaptureIlluminationLayer(IlluminationPart& part, RE::BGSTextureSet* set);
	/** @brief Preserve physical textures and constants while the source property is still live. */
	void CapturePhysicalMaterial(IlluminationPart& part, const RE::BSShaderProperty& property,
		const RE::BSLightingShaderMaterialBase& lighting, RE::BSTextureSet* textures, const RE::BSGeometry* geometry,
		const IlluminationPlacement* placement, uint32_t ordinal);
}
