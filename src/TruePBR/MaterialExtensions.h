#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <set>

/** @brief Per-material overrides and the live settings they depend on. */
template <class TextureSet, class MaterialObject>
struct PBRMaterialExtensions
{
	TextureSet* textureSetData = nullptr;
	MaterialObject* materialObjectData = nullptr;
	std::optional<std::array<float, 4>> nifThinSurfaceParameters;
	std::optional<std::array<float, 2>> nifFuzzParameters;
	/**
	 * FormID of the TESObjectREFR whose Clone3D call last wrote MATO data to this
	 * material.  Used by the fork-before-write check to detect when a pooled material
	 * instance would be overwritten by a different ref, triggering a clone instead.
	 */
	std::uint32_t lastOwnerRefFormID = 0;

	/** @brief Only settings-backed materials need live updates. */
	bool NeedsUpdates() const { return textureSetData || materialObjectData; }

	/** @brief Copy overrides and update membership while the material registry is locked. */
	template <class Material>
	void Assign(Material* material, std::set<Material*>& all, const PBRMaterialExtensions& updated)
	{
		if (updated.NeedsUpdates() != NeedsUpdates()) {
			if (updated.NeedsUpdates()) {
				all.insert(material);
			} else {
				all.erase(material);
			}
		}
		*this = updated;
	}
};
