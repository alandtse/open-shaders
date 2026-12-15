// Unit tests for the NR material-strength helper, the material-map filter and the Tuning values they build.

#include "Features/Upscaling/NeuralRendering/ContextProfile.h"
#include "Features/Upscaling/NeuralRendering/MaterialMap.h"
#include "Features/Upscaling/NeuralRendering/MaterialStrength.h"
#include "Features/Upscaling/NeuralRendering/Tuning.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <limits>

TEST_CASE("MaterialStrength indices match the NeuralRenderingCategory ids", "[nr]")
{
	REQUIRE(NR::MaterialStrength::kNone == 0u);
	REQUIRE(NR::MaterialStrength::kSkin == 1u);
	REQUIRE(NR::MaterialStrength::kHair == 2u);
	REQUIRE(NR::MaterialStrength::kEyes == 3u);
	REQUIRE(NR::MaterialStrength::kFoliage == 4u);
	REQUIRE(NR::MaterialStrength::kLandscape == 5u);
	REQUIRE(NR::MaterialStrength::kCloth == 6u);
	REQUIRE(NR::MaterialStrength::kMetal == 7u);
	REQUIRE(NR::MaterialStrength::kCount == 8u);
}

TEST_CASE("MaterialStrength Sanitize bounds every strength and the softness radius", "[nr]")
{
	const NR::MaterialStrength::Values values{ { -1.0f, 2.0f, 0.25f, std::numeric_limits<float>::quiet_NaN(), 0.5f, 1.0f, 0.75f, std::numeric_limits<float>::infinity() },
		{ std::numeric_limits<float>::quiet_NaN(), -1.0f, 2.0f, 0.25f, 1.0f, 0.5f, std::numeric_limits<float>::infinity(), 0.75f }, 100u };
	const auto sanitized = NR::MaterialStrength::Sanitize(values);
	REQUIRE(sanitized.strength[NR::MaterialStrength::kNone] == 0.0f);
	REQUIRE(sanitized.strength[NR::MaterialStrength::kSkin] == 1.0f);
	REQUIRE(sanitized.strength[NR::MaterialStrength::kHair] == Catch::Approx(0.25f));
	REQUIRE(sanitized.strength[NR::MaterialStrength::kEyes] == NR::MaterialStrength::kDefaults[NR::MaterialStrength::kEyes]);
	REQUIRE(sanitized.strength[NR::MaterialStrength::kFoliage] == Catch::Approx(0.5f));
	REQUIRE(sanitized.strength[NR::MaterialStrength::kLandscape] == 1.0f);
	REQUIRE(sanitized.strength[NR::MaterialStrength::kCloth] == Catch::Approx(0.75f));
	REQUIRE(sanitized.strength[NR::MaterialStrength::kMetal] == NR::MaterialStrength::kDefaults[NR::MaterialStrength::kMetal]);
	REQUIRE(sanitized.structure[NR::MaterialStrength::kNone] == NR::MaterialStrength::kDefaults[NR::MaterialStrength::kNone]);
	REQUIRE(sanitized.structure[NR::MaterialStrength::kSkin] == 0.0f);
	REQUIRE(sanitized.structure[NR::MaterialStrength::kHair] == 1.0f);
	REQUIRE(sanitized.structure[NR::MaterialStrength::kEyes] == Catch::Approx(0.25f));
	REQUIRE(sanitized.structure[NR::MaterialStrength::kFoliage] == 1.0f);
	REQUIRE(sanitized.structure[NR::MaterialStrength::kLandscape] == Catch::Approx(0.5f));
	REQUIRE(sanitized.structure[NR::MaterialStrength::kCloth] == NR::MaterialStrength::kDefaults[NR::MaterialStrength::kCloth]);
	REQUIRE(sanitized.structure[NR::MaterialStrength::kMetal] == Catch::Approx(0.75f));
	REQUIRE(sanitized.edgeSoftness == NR::MaterialStrength::kMaxEdgeSoftness);
}

TEST_CASE("MaterialStrengths places the tuning fields in category id order with the product defaults", "[nr]")
{
	const auto defaultValues = NR::Tuning{}.MaterialStrengths();
	for (const auto strength : defaultValues.strength)
		REQUIRE(strength == 1.0f);
	for (const auto structure : defaultValues.structure)
		REQUIRE(structure == 1.0f);
	REQUIRE(defaultValues.edgeSoftness == 2u);

	NR::Tuning tuning;
	tuning.strengthOther = 0.6f;
	tuning.strengthSkin = 0.1f;
	tuning.strengthHair = 0.2f;
	tuning.strengthEyes = 0.3f;
	tuning.strengthFoliage = 0.4f;
	tuning.strengthLandscape = 0.5f;
	tuning.strengthCloth = 0.7f;
	tuning.strengthMetal = 0.8f;
	tuning.structureOther = 0.9f;
	tuning.structureSkin = 0.15f;
	tuning.structureHair = 0.25f;
	tuning.structureEyes = 0.35f;
	tuning.structureFoliage = 0.45f;
	tuning.structureLandscape = 0.55f;
	tuning.structureCloth = 0.65f;
	tuning.structureMetal = 0.75f;
	tuning.strengthEdgeSoftness = 3;
	const auto values = tuning.MaterialStrengths();
	REQUIRE(values.strength[NR::MaterialStrength::kNone] == Catch::Approx(0.6f));
	REQUIRE(values.strength[NR::MaterialStrength::kSkin] == Catch::Approx(0.1f));
	REQUIRE(values.strength[NR::MaterialStrength::kHair] == Catch::Approx(0.2f));
	REQUIRE(values.strength[NR::MaterialStrength::kEyes] == Catch::Approx(0.3f));
	REQUIRE(values.strength[NR::MaterialStrength::kFoliage] == Catch::Approx(0.4f));
	REQUIRE(values.strength[NR::MaterialStrength::kLandscape] == Catch::Approx(0.5f));
	REQUIRE(values.strength[NR::MaterialStrength::kCloth] == Catch::Approx(0.7f));
	REQUIRE(values.strength[NR::MaterialStrength::kMetal] == Catch::Approx(0.8f));
	REQUIRE(values.structure[NR::MaterialStrength::kNone] == Catch::Approx(0.9f));
	REQUIRE(values.structure[NR::MaterialStrength::kSkin] == Catch::Approx(0.15f));
	REQUIRE(values.structure[NR::MaterialStrength::kHair] == Catch::Approx(0.25f));
	REQUIRE(values.structure[NR::MaterialStrength::kEyes] == Catch::Approx(0.35f));
	REQUIRE(values.structure[NR::MaterialStrength::kFoliage] == Catch::Approx(0.45f));
	REQUIRE(values.structure[NR::MaterialStrength::kLandscape] == Catch::Approx(0.55f));
	REQUIRE(values.structure[NR::MaterialStrength::kCloth] == Catch::Approx(0.65f));
	REQUIRE(values.structure[NR::MaterialStrength::kMetal] == Catch::Approx(0.75f));
	REQUIRE(values.edgeSoftness == 3u);
}

TEST_CASE("Tuning Sanitize writes the bounded material strengths back", "[nr]")
{
	NR::Tuning tuning;
	tuning.strengthSkin = 5.0f;
	tuning.strengthOther = -2.0f;
	tuning.strengthHair = std::numeric_limits<float>::infinity();
	tuning.structureSkin = 5.0f;
	tuning.structureOther = -2.0f;
	tuning.structureHair = std::numeric_limits<float>::infinity();
	tuning.strengthEdgeSoftness = 9;
	tuning.Sanitize();
	REQUIRE(tuning.strengthSkin == 1.0f);
	REQUIRE(tuning.strengthOther == 0.0f);
	REQUIRE(tuning.strengthHair == 1.0f);
	REQUIRE(tuning.structureSkin == 1.0f);
	REQUIRE(tuning.structureOther == 0.0f);
	REQUIRE(tuning.structureHair == 1.0f);
	REQUIRE(tuning.strengthEdgeSoftness == NR::MaterialStrength::kMaxEdgeSoftness);
}

TEST_CASE("Structure edits are tracked separately from strength edits", "[nr]")
{
	using namespace NR::MaterialStrength;
	Values values;
	REQUIRE_FALSE(HasEdits(values));
	REQUIRE_FALSE(HasStructureEdits(values));
	REQUIRE_FALSE(HasMaskEdits(values));
	for (uint32_t category = 0; category < kCount; ++category) {
		auto structureEdited = values;
		structureEdited.structure[category] = 0.5f;
		REQUIRE_FALSE(HasEdits(structureEdited));
		REQUIRE(HasStructureEdits(structureEdited));
		REQUIRE(HasMaskEdits(structureEdited));
		REQUIRE(PlanMaskUpdate(structureEdited, true) == MaskUpdate::kDraw);

		auto strengthEdited = values;
		strengthEdited.strength[category] = 0.5f;
		REQUIRE(HasEdits(strengthEdited));
		REQUIRE_FALSE(HasStructureEdits(strengthEdited));
		REQUIRE(HasMaskEdits(strengthEdited));
	}
}

TEST_CASE("Material strength is off by default", "[nr]")
{
	REQUIRE_FALSE(NR::Tuning{}.materialStrength);
}

TEST_CASE("Skipping identity category work preserves the latched dialogue protection lane", "[nr]")
{
	NR::Context::Profiles profiles;
	profiles.dialogue.scope = NR::Context::ScopeOverride::kSkinHairEyes;
	const auto normal = NR::Context::EffectiveTuning({}, profiles, NR::Context::Kind::kNormal);
	const auto dialogue = NR::Context::EffectiveTuning({}, profiles, NR::Context::Kind::kDialogue);
	REQUIRE(normal.materialStrength);
	REQUIRE(dialogue.materialStrength);
	REQUIRE_FALSE(NR::MaterialStrength::HasEdits(normal.MaterialStrengths()));
	REQUIRE(NR::MaterialStrength::HasEdits(dialogue.MaterialStrengths()));
	REQUIRE(NR::MaterialStrength::PlanMaskUpdate(normal.MaterialStrengths(), false) == NR::MaterialStrength::MaskUpdate::kClear);
	REQUIRE(NR::MaterialStrength::PlanMaskUpdate(normal.MaterialStrengths(), true) == NR::MaterialStrength::MaskUpdate::kReuse);
}

TEST_CASE("Invalid material strengths sanitize to an identity selection", "[nr]")
{
	using namespace NR::MaterialStrength;
	auto invalid = Values{};
	invalid.strength.fill(std::numeric_limits<float>::quiet_NaN());
	invalid.structure.fill(std::numeric_limits<float>::quiet_NaN());
	REQUIRE_FALSE(HasEdits(Sanitize(invalid)));
	REQUIRE_FALSE(HasStructureEdits(Sanitize(invalid)));
	REQUIRE_FALSE(HasMaskEdits(Sanitize(invalid)));
}

TEST_CASE("MaterialMap filter bits follow the NeuralRenderingCategory ids", "[nr]")
{
	REQUIRE(NR::MaterialMap::kBits == 8u);
	REQUIRE(NR::MaterialMap::kBits == NR::MaterialStrength::kCount);
	REQUIRE(NR::MaterialMap::kAllCategories == 0xFFu);
	REQUIRE(NR::MaterialMap::Bit(NR::MaterialStrength::kNone) == 0x01u);
	REQUIRE(NR::MaterialMap::Bit(NR::MaterialStrength::kSkin) == 0x02u);
	REQUIRE(NR::MaterialMap::Bit(NR::MaterialStrength::kLandscape) == 0x20u);
	REQUIRE(NR::MaterialMap::Bit(NR::MaterialStrength::kMetal) == 0x80u);
	REQUIRE(NR::MaterialMap::Bit(NR::MaterialMap::kBits) == 0u);
}

TEST_CASE("MaterialMap Sanitize keeps only the eight category bits", "[nr]")
{
	REQUIRE(NR::MaterialMap::Sanitize(0xFFFFFFFFu) == NR::MaterialMap::kAllCategories);
	REQUIRE(NR::MaterialMap::Sanitize(0u) == 0u);
	const uint32_t skinOnly = NR::MaterialMap::Bit(NR::MaterialStrength::kSkin);
	REQUIRE(NR::MaterialMap::Sanitize(skinOnly | 0xFFFFFF00u) == skinOnly);
}

TEST_CASE("MaterialMap Contains follows one category's bit", "[nr]")
{
	const uint32_t skinAndEyes = NR::MaterialMap::Bit(NR::MaterialStrength::kSkin) | NR::MaterialMap::Bit(NR::MaterialStrength::kEyes);
	REQUIRE(NR::MaterialMap::Contains(skinAndEyes, NR::MaterialStrength::kSkin));
	REQUIRE(NR::MaterialMap::Contains(skinAndEyes, NR::MaterialStrength::kEyes));
	REQUIRE_FALSE(NR::MaterialMap::Contains(skinAndEyes, NR::MaterialStrength::kHair));
	REQUIRE_FALSE(NR::MaterialMap::Contains(0u, NR::MaterialStrength::kNone));
	REQUIRE(NR::MaterialMap::Contains(NR::MaterialMap::kAllCategories, NR::MaterialStrength::kLandscape));
	REQUIRE_FALSE(NR::MaterialMap::Contains(NR::MaterialMap::kAllCategories, NR::MaterialMap::kBits));
}

TEST_CASE("MaterialMap Set toggles one category and leaves the others", "[nr]")
{
	uint32_t filter = NR::MaterialMap::kAllCategories;
	filter = NR::MaterialMap::Set(filter, NR::MaterialStrength::kEyes, false);
	REQUIRE(filter == (NR::MaterialMap::kAllCategories & ~NR::MaterialMap::Bit(NR::MaterialStrength::kEyes)));
	REQUIRE_FALSE(NR::MaterialMap::Contains(filter, NR::MaterialStrength::kEyes));
	REQUIRE(NR::MaterialMap::Contains(filter, NR::MaterialStrength::kSkin));
	filter = NR::MaterialMap::Set(filter, NR::MaterialStrength::kEyes, true);
	REQUIRE(filter == NR::MaterialMap::kAllCategories);
	REQUIRE(NR::MaterialMap::Set(0u, NR::MaterialStrength::kNone, true) == NR::MaterialMap::Bit(NR::MaterialStrength::kNone));
}

TEST_CASE("Tuning Sanitize bounds the material map mode and filter", "[nr]")
{
	NR::Tuning tuning;
	REQUIRE_FALSE(tuning.showMaterialMap);
	REQUIRE(tuning.materialMapMode == static_cast<uint32_t>(NR::MaterialMap::Mode::kCategory));
	REQUIRE(tuning.materialMapFilter == NR::MaterialMap::kAllCategories);

	tuning.materialMapMode = 9;
	tuning.materialMapFilter = 0xFFFFFFFFu;
	tuning.Sanitize();
	REQUIRE(tuning.materialMapMode == NR::MaterialMap::kMaxMode);
	REQUIRE(tuning.materialMapFilter == NR::MaterialMap::kAllCategories);
}

TEST_CASE("MaterialMap legend colours match the shader's DebugColor", "[nr]")
{
	constexpr float expected[NR::MaterialMap::kBits][3]{
		{ 0.05f, 0.05f, 0.05f }, { 1.0f, 0.0f, 0.0f }, { 1.0f, 0.5f, 0.0f },
		{ 1.0f, 1.0f, 0.0f }, { 0.0f, 1.0f, 0.0f }, { 0.0f, 1.0f, 1.0f },
		{ 1.0f, 0.0f, 1.0f }, { 1.0f, 1.0f, 1.0f }
	};
	for (uint32_t i = 0; i < NR::MaterialMap::kBits; ++i) {
		REQUIRE(NR::MaterialMap::kColors[i].r == expected[i][0]);
		REQUIRE(NR::MaterialMap::kColors[i].g == expected[i][1]);
		REQUIRE(NR::MaterialMap::kColors[i].b == expected[i][2]);
	}
}

TEST_CASE("Selecting materials sets their strength and keeps the by-material switch in step", "[nr]")
{
	NR::Tuning tuning;
	REQUIRE_FALSE(tuning.materialStrength);
	for (uint32_t category = 0; category < NR::MaterialStrength::kCount; ++category)
		REQUIRE(tuning.MaterialSelected(category));

	tuning.SetMaterialSelected(NR::MaterialStrength::kFoliage, false);
	REQUIRE(tuning.strengthFoliage == 0.0f);
	REQUIRE_FALSE(tuning.MaterialSelected(NR::MaterialStrength::kFoliage));
	REQUIRE(tuning.MaterialSelected(NR::MaterialStrength::kSkin));
	REQUIRE(tuning.materialStrength);

	tuning.SetMaterialSelected(NR::MaterialStrength::kFoliage, true);
	REQUIRE(tuning.strengthFoliage == 1.0f);
	REQUIRE_FALSE(tuning.materialStrength);
}

TEST_CASE("A partial strength counts as selected and keeps the by-material switch on", "[nr]")
{
	NR::Tuning tuning;
	tuning.strengthHair = 0.4f;
	tuning.SyncMaterialSwitch();
	REQUIRE(tuning.MaterialSelected(NR::MaterialStrength::kHair));
	REQUIRE(tuning.materialStrength);

	tuning.strengthHair = 1.0f;
	tuning.SyncMaterialSwitch();
	REQUIRE_FALSE(tuning.materialStrength);
}

TEST_CASE("Characters Only selects exactly skin, hair and eyes", "[nr]")
{
	NR::Tuning tuning;
	for (uint32_t category = 0; category < NR::MaterialStrength::kCount; ++category)
		tuning.SetMaterialSelected(category, NR::MaterialStrength::kCharactersOnly[category] > NR::MaterialStrength::kMinStrength);
	REQUIRE(tuning.materialStrength);
	REQUIRE(tuning.MaterialStrengths().strength == NR::MaterialStrength::kCharactersOnly);
}

TEST_CASE("An id outside the category range selects nothing", "[nr]")
{
	NR::Tuning tuning;
	REQUIRE_FALSE(tuning.MaterialSelected(NR::MaterialStrength::kCount));
	tuning.SetMaterialSelected(NR::MaterialStrength::kCount, false);
	REQUIRE_FALSE(tuning.materialStrength);
}

TEST_CASE("MaterialMap strength ramp matches the shader's StrengthColor stops", "[nr]")
{
	constexpr float expected[5][3]{
		{ 0.19f, 0.07f, 0.23f }, { 0.25f, 0.55f, 0.99f }, { 0.21f, 0.91f, 0.51f },
		{ 0.96f, 0.81f, 0.20f }, { 0.48f, 0.02f, 0.01f }
	};
	for (uint32_t i = 0; i < 5; ++i) {
		REQUIRE(NR::MaterialMap::kStrengthRamp[i].r == expected[i][0]);
		REQUIRE(NR::MaterialMap::kStrengthRamp[i].g == expected[i][1]);
		REQUIRE(NR::MaterialMap::kStrengthRamp[i].b == expected[i][2]);
	}
}
