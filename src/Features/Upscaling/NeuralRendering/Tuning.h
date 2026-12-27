#pragma once

#include "MaterialMap.h"
#include "MaterialStrength.h"
#include "PeripheralCompression.h"
#include "Utils/MathUtils.h"
#include "Utils/StringUtils.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <string>
#include <string_view>

namespace NR
{
	/** @brief Longest runtime subfolder name accepted. */
	inline constexpr size_t kMaxRuntimeVariantLength = 64;

	/**
	 * @brief True for the name of one subfolder of the runtime directory that Windows resolves to a folder:
	 *        no separators, drive, wildcard or control character, not a relative step, no trailing dot or
	 *        space, not a device name such as CON or COM1, and at most kMaxRuntimeVariantLength bytes.
	 */
	inline bool IsValidRuntimeVariant(std::string_view name)
	{
		if (name.empty() || name.size() > kMaxRuntimeVariantLength || name == "." || name == ".." || name.back() == '.' || name.back() == ' ')
			return false;
		if (name.find_first_of("\\/:*?\"<>|") != std::string_view::npos)
			return false;
		if (std::any_of(name.begin(), name.end(), [](unsigned char c) { return c < 0x20; }))
			return false;
		const std::string stem = Util::ToUpperAscii(name.substr(0, name.find('.')));
		if (stem == "CON" || stem == "PRN" || stem == "AUX" || stem == "NUL")
			return false;
		return !(stem.size() == 4 && (stem.starts_with("COM") || stem.starts_with("LPT")) && stem[3] >= '1' && stem[3] <= '9');
	}

	/** @brief Appearance and evaluation-scope controls for the full-resolution Feature 18 pass. */
	struct Tuning
	{
		static constexpr float kMinStrength = 0.0f, kMaxStrength = 2.0f;
		/** @brief Feature 18 clamps Intensity here, so a larger value changes nothing. */
		static constexpr float kMaxIntensity = 1.0f;
		static constexpr float kDefaultStrength = 1.0f, kAutomaticSkinStructure = -1.0f;
		static constexpr float kMinColorStrength = 0.0f, kMaxColorStrength = 1.0f, kDefaultColorStrength = 0.0f;
		static constexpr uint32_t kMaxStyle = 2;
		static constexpr float kMinModelScale = 0.25f, kMaxModelScale = 1.0f;
		static constexpr uint32_t kRegionFitPadded = 0, kRegionFitTight = 1, kMaxRegionFit = kRegionFitTight;
		static constexpr uint32_t kMaxSkipFrameGapMode = 1;
		static constexpr uint32_t kMaxFlatReuseInterval = 4;
		static constexpr uint32_t kMinSkipFrameInterval = 2, kMaxSkipFrameInterval = 4;
		static constexpr uint32_t kDefaultSkipFrameInterval = 2, kProfileSkipFrameInterval = 3;
		static constexpr float kDefaultFlatReuseTurnDegrees = 1.0f, kMaxFlatReuseTurnDegrees = 10.0f;
		static constexpr float kDefaultFlatReuseMoveUnits = 12.0f, kMaxFlatReuseMoveUnits = 100.0f;
		static constexpr uint32_t kMaxModelPreset = 1;
		uint32_t style = 0;
		float intensity = kDefaultStrength;
		/** @brief Scales the finished edit in the composite: 0 leaves the frame unchanged, above 1 exaggerates the model's tone edit. */
		float overallStrength = kDefaultStrength;
		float localToneStrength = kDefaultStrength;
		float localStructureStrength = kDefaultStrength;
		float skinStructureStrength = kAutomaticSkinStructure;
		/**
		 * @brief How much of the model's colour shift the composite applies on top of its brightness edit:
		 *        0 keeps the game's hue and chroma, 1 takes the model's per-channel shift in full.
		 */
		float colorStrength = kDefaultColorStrength;
		/** @brief Per-category multipliers on the composited tone edit, from the deferred Masks2 category. */
		float skinToneStrength = kDefaultStrength;
		float hairToneStrength = kDefaultStrength;
		float eyeToneStrength = kDefaultStrength;
		float foliageToneStrength = kDefaultStrength;
		float landscapeToneStrength = kDefaultStrength;
		bool useAutoMask = true;
		/**
		 * @brief Restricts NR's evaluation to a crop around the most prominent visible actor.
		 *        Off by default: it trades full-frame NR quality for GPU time, and the
		 *        periphery falls back to pre-NR content. The published crop is always
		 *        stabilised, so a candidate that jitters does not reset the history.
		 */
		bool regionOfInterest = false;
		/**
		 * @brief Draws the evaluated crop as an outline over the frame and a preview in the settings
		 *        panel. Off by default; a debug view only, and it draws nothing unless a crop is active.
		 */
		bool regionOverlay = false;
		/**
		 * @brief How the crop is fit to the tracked actor's projected bounds: the padded crop, or the
		 *        aligned bounds alone. Developer-only; the tight fit is for checking what the crop covers.
		 */
		uint32_t regionFit = kRegionFitPadded;
		/**
		 * @brief Grows the crop to cover the next most prominent actors as long as it stays small.
		 *        Developer-only; the default tracks a single actor.
		 */
		bool regionGroup = false;
		/** @brief On VR with foveation active, evaluates only the foveated region, intersected with the tracked crop when one is set. */
		bool regionFollowFoveation = true;
		/**
		 * @brief Evaluates the second eye on a second compute queue so the two eyes' launch-bound model runs
		 *        overlap. VR only; the output is the same as one queue. On by default, and falls back to one
		 *        queue by itself if the second queue cannot be created or an evaluate fails on it.
		 */
		bool parallelEyes = true;
		/** @brief Suspend NR during player combat and resume after three peaceful, unpaused seconds. */
		bool pauseInCombat = false;
		/** @brief Loads a 310.8.x or 310.9.x runtime outside the pinned digests, without developer mode; its output is unverified. */
		bool allowUnverifiedRuntime = false;
		/**
		 * @brief Subfolder of the runtime directory whose nvngx_dlssnr.dll to load; empty is the file in the
		 *        directory itself. Changing it unloads the runtime and loads the other build.
		 */
		std::string runtimeVariant;
		/**
		 * @brief Applies NR by material through the graded protection lane, so a material's
		 *        strength decides how strongly NR shows there. On exactly when some strength is below
		 *        full (SyncMaterialSwitch keeps it so); it needs the deferred pass's material lane, and
		 *        without it the whole frame is processed. It changes where the effect appears, not how
		 *        much GPU time it costs.
		 */
		bool materialStrength = false;
		/** @brief NR strength per material, 1 applies it fully and 0 bypasses it there. Unlabelled pixels use strengthOther. */
		float strengthSkin = 1.0f, strengthHair = 1.0f, strengthEyes = 1.0f;
		float strengthFoliage = 1.0f, strengthLandscape = 1.0f, strengthCloth = 1.0f, strengthMetal = 1.0f, strengthOther = 1.0f;
		/** @brief NR structure edit strength per material, 1 applies it fully and 0 removes it there. Unlabelled pixels use structureOther. */
		float structureSkin = 1.0f, structureHair = 1.0f, structureEyes = 1.0f;
		float structureFoliage = 1.0f, structureLandscape = 1.0f, structureCloth = 1.0f, structureMetal = 1.0f, structureOther = 1.0f;
		/** @brief Box-filter radius, in pixels, that blends each material's strength into its neighbours. */
		uint32_t strengthEdgeSoftness = 2;
		/**
		 * @brief Draws the deferred material lane instead of the composited image, so the pixels each
		 *        material covers can be checked on a real character. A debug view; off by default and
		 *        needing the deferred pass, and it costs no GPU time beyond the existing composite.
		 */
		bool showMaterialMap = false;
		/** @brief MaterialMap::Mode the map draws: the category's debug colour, or its by-material strength. */
		uint32_t materialMapMode = static_cast<uint32_t>(MaterialMap::Mode::kCategory);
		/** @brief Which categories the map draws, one bit per NeuralRenderingCategory id; all eight by default. */
		uint32_t materialMapFilter = MaterialMap::kAllCategories;
		/**
		 * @brief Evaluates the model for one eye per frame and reuses the other eye's reprojected gain.
		 *        VR-only: it halves the model cost at the price of a synthesized gain for one eye,
		 *        so it is off by default and the Performance profile turns it on.
		 */
		bool skipFrameReuse = false;
		/** @brief What a gap evaluation tells the model: 0 doubles its motion and frame time, 1 resets its history. */
		uint32_t skipFrameGapMode = 0;
		/** @brief VR only: frames between model runs on each eye while the stagger is on; 2 alternates the eyes. */
		uint32_t skipFrameInterval = kDefaultSkipFrameInterval;
		/**
		 * @brief Flat only: runs the model once per this many frames and reuses its reprojected gain on the rest.
		 *        1 runs it every frame and is the default, because a reused frame carries the model's tone edit
		 *        but not its detail.
		 */
		uint32_t flatReuseInterval = 1;
		/** @brief Flat reuse runs the model off its turn when the camera turns more than this many degrees in a frame; 0 never. */
		float flatReuseMaxTurnDegrees = kDefaultFlatReuseTurnDegrees;
		/** @brief Flat reuse runs the model off its turn when the camera moves more than this many world units in a frame; 0 never. */
		float flatReuseMaxMoveUnits = kDefaultFlatReuseMoveUnits;
		/**
		 * @brief Runs the model at this fraction of the eye size and upsamples its tone gain onto the
		 *        full-resolution frame. 1 is the full-resolution pass.
		 */
		float modelScale = kMaxModelScale;
		/** @brief Peripheral sampling, 0 off to 100 maximum compression; independent of modelScale. */
		uint32_t peripheralCompressionPercent = 0;
		/**
		 * @brief Which network a 310.9 or newer runtime creates: 0 the original 310.8 network, 1 the
		 *        newest it ships (the faster one). A 310.8 runtime has one network and ignores it.
		 */
		uint32_t modelPreset = 0;
		/** @brief Uses RGB-guided reconstruction for reduced grids; the developer-only control applies at every log level. */
		bool modelGuidedUpsample = true;
		/**
		 * @brief Evaluates both eyes as one side-by-side image on a single Feature 18 instance, which saves
		 *        the per-instance cost of the second eye but changes the model's result by position.
		 *        Developer-only and VR-only; it takes precedence over the eye stagger and combines with the
		 *        model scale.
		 */
		bool sbsEvaluate = false;
		/**
		 * @brief With a model scale or sbsEvaluate, also evaluates each eye alone at full size every frame
		 *        so a verify capture can compare the two. Developer-only; roughly doubles the model cost.
		 */
		bool modelVerify = false;
		/** @brief Feeds eye 0's model inputs to both eyes, so the two eyes' model outputs can be compared like for like. Developer-only; the right eye's picture is wrong while on. */
		bool mirrorEyes = false;
		/** @brief A reused pixel whose own previous gain is rejected takes the other eye's model gain of this frame. */
		bool crossEyeGain = true;

		/** @brief The strength field of each material, indexed by NeuralRenderingCategory id; the one place that mapping lives. */
		static constexpr std::array<float Tuning::*, MaterialStrength::kCount> StrengthMembers()
		{
			return { &Tuning::strengthOther, &Tuning::strengthSkin, &Tuning::strengthHair, &Tuning::strengthEyes, &Tuning::strengthFoliage, &Tuning::strengthLandscape, &Tuning::strengthCloth, &Tuning::strengthMetal };
		}

		/** @brief The structure field of each material, indexed by NeuralRenderingCategory id; mirrors StrengthMembers. */
		static constexpr std::array<float Tuning::*, MaterialStrength::kCount> StructureMembers()
		{
			return { &Tuning::structureOther, &Tuning::structureSkin, &Tuning::structureHair, &Tuning::structureEyes, &Tuning::structureFoliage, &Tuning::structureLandscape, &Tuning::structureCloth, &Tuning::structureMetal };
		}

		/** @brief Bounds and orders the material strengths for the shader's cbuffer and NeuralRenderingCategory ids. */
		[[nodiscard]] MaterialStrength::Values MaterialStrengths() const
		{
			MaterialStrength::Values values;
			const auto strengthMembers = StrengthMembers();
			const auto structureMembers = StructureMembers();
			for (uint32_t category = 0; category < MaterialStrength::kCount; ++category) {
				values.strength[category] = this->*strengthMembers[category];
				values.structure[category] = this->*structureMembers[category];
			}
			values.edgeSoftness = strengthEdgeSoftness;
			return MaterialStrength::Sanitize(values);
		}

		/** @brief Whether the material with this NeuralRenderingCategory id has any strength, the state its checkbox shows. */
		[[nodiscard]] bool MaterialSelected(uint32_t category) const
		{
			return category < MaterialStrength::kCount && MaterialStrengths().strength[category] > MaterialStrength::kMinStrength;
		}

		/** @brief Selects or clears one material (strength 1 or 0), then keeps the by-material switch in step. */
		void SetMaterialSelected(uint32_t category, bool selected)
		{
			if (category >= MaterialStrength::kCount)
				return;
			this->*StrengthMembers()[category] = selected ? MaterialStrength::kMaxStrength : MaterialStrength::kMinStrength;
			SyncMaterialSwitch();
		}

		/** @brief Turns by-material on exactly when some material is below full strength, so all at full is the unfiltered frame. */
		void SyncMaterialSwitch()
		{
			const auto values = MaterialStrengths().strength;
			materialStrength = std::any_of(values.begin(), values.end(), [](float value) { return value < MaterialStrength::kMaxStrength; });
		}

		/** @brief Whether a value the runtime reads when it creates the model differs, so existing features must be rebuilt. */
		[[nodiscard]] bool CreationValuesDiffer(const Tuning& other) const
		{
			return useAutoMask != other.useAutoMask;
		}

		/** @brief The strengths the composite applies to the model's edit. */
		struct CompositeStrengths
		{
			float toneLow, toneHigh, color;
		};

		/** @brief Applies the overall strength; colour fades with it but is never boosted, since amplified colour tints the frame. */
		[[nodiscard]] CompositeStrengths ResolveCompositeStrengths() const
		{
			return { localToneStrength * overallStrength, localStructureStrength * overallStrength,
				colorStrength * std::min(overallStrength, kDefaultStrength) };
		}

		/** @brief Writes the eight strengths, in NeuralRenderingCategory id order, leaving the by-material switch alone. */
		void ApplyStrengths(const std::array<float, MaterialStrength::kCount>& strengths)
		{
			const auto members = StrengthMembers();
			for (uint32_t category = 0; category < MaterialStrength::kCount; ++category)
				this->*members[category] = strengths[category];
		}

		/** @brief Bounds user input to the reference runtime's tuning range and to the crop's dependencies. */
		void Sanitize()
		{
			style = std::min(style, kMaxStyle);
			regionFit = std::min(regionFit, kMaxRegionFit);
			intensity = Util::ClampFinite(intensity, kMinStrength, kMaxIntensity, kDefaultStrength);
			for (auto* strength : { &overallStrength, &localToneStrength, &localStructureStrength,
					 &skinToneStrength, &hairToneStrength, &eyeToneStrength, &foliageToneStrength, &landscapeToneStrength })
				*strength = Util::ClampFinite(*strength, kMinStrength, kMaxStrength, kDefaultStrength);
			skinStructureStrength = Util::ClampFinite(skinStructureStrength, kAutomaticSkinStructure, kMaxStrength, kAutomaticSkinStructure);
			colorStrength = Util::ClampFinite(colorStrength, kMinColorStrength, kMaxColorStrength, kDefaultColorStrength);
			const auto materialStrengths = MaterialStrengths();
			strengthOther = materialStrengths.strength[MaterialStrength::kNone];
			strengthSkin = materialStrengths.strength[MaterialStrength::kSkin];
			strengthHair = materialStrengths.strength[MaterialStrength::kHair];
			strengthEyes = materialStrengths.strength[MaterialStrength::kEyes];
			strengthFoliage = materialStrengths.strength[MaterialStrength::kFoliage];
			strengthLandscape = materialStrengths.strength[MaterialStrength::kLandscape];
			strengthCloth = materialStrengths.strength[MaterialStrength::kCloth];
			strengthMetal = materialStrengths.strength[MaterialStrength::kMetal];
			structureOther = materialStrengths.structure[MaterialStrength::kNone];
			structureSkin = materialStrengths.structure[MaterialStrength::kSkin];
			structureHair = materialStrengths.structure[MaterialStrength::kHair];
			structureEyes = materialStrengths.structure[MaterialStrength::kEyes];
			structureFoliage = materialStrengths.structure[MaterialStrength::kFoliage];
			structureLandscape = materialStrengths.structure[MaterialStrength::kLandscape];
			structureCloth = materialStrengths.structure[MaterialStrength::kCloth];
			structureMetal = materialStrengths.structure[MaterialStrength::kMetal];
			strengthEdgeSoftness = materialStrengths.edgeSoftness;
			materialMapMode = std::min(materialMapMode, MaterialMap::kMaxMode);
			materialMapFilter = MaterialMap::Sanitize(materialMapFilter);
			skipFrameGapMode = std::min(skipFrameGapMode, kMaxSkipFrameGapMode);
			skipFrameInterval = std::clamp(skipFrameInterval, kMinSkipFrameInterval, kMaxSkipFrameInterval);
			flatReuseInterval = std::clamp(flatReuseInterval, 1u, kMaxFlatReuseInterval);
			flatReuseMaxTurnDegrees = std::isfinite(flatReuseMaxTurnDegrees) ? std::clamp(flatReuseMaxTurnDegrees, 0.0f, kMaxFlatReuseTurnDegrees) : kDefaultFlatReuseTurnDegrees;
			flatReuseMaxMoveUnits = std::isfinite(flatReuseMaxMoveUnits) ? std::clamp(flatReuseMaxMoveUnits, 0.0f, kMaxFlatReuseMoveUnits) : kDefaultFlatReuseMoveUnits;
			modelPreset = std::min(modelPreset, kMaxModelPreset);
			if (!IsValidRuntimeVariant(runtimeVariant))
				runtimeVariant.clear();
			modelScale = Util::ClampFinite(modelScale, kMinModelScale, kMaxModelScale, kMaxModelScale);
			peripheralCompressionPercent = std::min(peripheralCompressionPercent, kMaximumPeripheralCompressionPercent);
			// The crop controls act only through a tracked crop, so none of them can stay set without
			// it: a retained value reads as active while the pass ignores it, whether it came from a
			// config file or from switching the crop off in the panel.
			if (!regionOfInterest) {
				regionOverlay = false;
				regionGroup = false;
				regionFit = kRegionFitPadded;
			}
		}
	};
}
