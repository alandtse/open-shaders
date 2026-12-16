#pragma once

#include <algorithm>
#include <array>
#include <cstdint>

namespace NR::MaterialStrength
{
	/** @brief Index of each strength, matching the NeuralRenderingCategory ids Masks2 encodes. */
	inline constexpr uint32_t kNone = 0, kSkin = 1, kHair = 2, kEyes = 3, kFoliage = 4, kLandscape = 5, kCloth = 6, kMetal = 7;
	/** @brief Number of strengths, one per NeuralRenderingCategory id. */
	inline constexpr uint32_t kCount = 8;
	/** @brief Range the shader's cbuffer reads: 1 applies NR fully to a material, 0 bypasses NR there. */
	inline constexpr float kMinStrength = 0.0f, kMaxStrength = 1.0f;
	/** @brief Largest edge-softness radius in pixels CategoryMaskCS.hlsl's box filter runs. */
	inline constexpr uint32_t kMaxEdgeSoftness = 4;
	/** @brief Strength a category gets by default and when the config supplies a non-finite value: NR on every material. */
	inline constexpr std::array<float, kCount> kDefaults{ 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f };
	/** @brief The Characters Only quick selection: skin, hair and eyes at full strength, every other material off. */
	inline constexpr std::array<float, kCount> kCharactersOnly{ 0.0f, 1.0f, 1.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f };

	/**
	 * @brief Per-category NR strength and structure strength in NeuralRenderingCategory id order
	 *        (None, Skin, Hair, Eyes, Foliage, Landscape, Cloth, Metal): one applies the edit fully
	 *        to the material, zero removes it. Edge softness is the box-filter radius, in pixels,
	 *        that blends a material's values into its neighbours.
	 */
	struct Values
	{
		std::array<float, kCount> strength = kDefaults;
		std::array<float, kCount> structure = kDefaults;
		uint32_t edgeSoftness = 0;
	};

	/** @brief Provider failures do not disable the independent source-resolution compositor. */
	[[nodiscard]] constexpr bool IsAvailable(bool reducedModel, bool providerRejected, bool providerDegraded, bool compositeDegraded) noexcept
	{
		return reducedModel ? !compositeDegraded : !providerRejected && !providerDegraded;
	}

	/** @brief Whether sanitized strengths reduce the neural edit on any material. */
	[[nodiscard]] constexpr bool HasEdits(const Values& values) noexcept
	{
		return std::any_of(values.strength.begin(), values.strength.end(), [](float strength) { return strength < kMaxStrength; });
	}

	/** @brief Whether sanitized structure strengths reduce the detail edit on any material. */
	[[nodiscard]] constexpr bool HasStructureEdits(const Values& values) noexcept
	{
		return std::any_of(values.structure.begin(), values.structure.end(), [](float structure) { return structure < kMaxStrength; });
	}

	/** @brief Whether any material strength or structure control mask differs from the identity mask. */
	[[nodiscard]] constexpr bool HasMaskEdits(const Values& values) noexcept
	{
		return HasEdits(values) || HasStructureEdits(values);
	}

	/** @brief Work needed to retain the provider's control-mask binding without repeating an identity mask. */
	enum class MaskUpdate
	{
		kReuse,
		kClear,
		kDraw
	};

	/** @brief An identity mask is cleared once after allocation or the last category edit. */
	[[nodiscard]] constexpr MaskUpdate PlanMaskUpdate(const Values& values, bool identityCached) noexcept
	{
		return HasMaskEdits(values) ? MaskUpdate::kDraw : (identityCached ? MaskUpdate::kReuse : MaskUpdate::kClear);
	}

}
