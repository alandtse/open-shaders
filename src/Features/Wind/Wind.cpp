#include "Wind.h"

#include "Features/Wind/TransientWindImpulse.h"
#include "Features/Wind/WindEffects/DragonWind.h"
#include "Features/Wind/WindEffects/ExplosionWindRouter.h"
#include "Features/Wind/WindEffects/FusRoDahWind.h"
#include "Features/Wind/WindEffects/HeavyImpactWindRouter.h"
#include "Features/Wind/WindEffects/ProjectileMagicWindRouter.h"
#include "Features/Wind/WindEffects/SpellShoutWindRouter.h"
#include "Features/Wind/WindEffects/StormCallWindRouter.h"
#include "Features/Wind/WindEffects/WeaponThrowVRWind.h"
#include "Features/Wind/WindMath.h"
#include "Globals.h"
#include "ShaderCache.h"
#include "State.h"
#include "Trees/TreeWindPatcher.h"
#include "Utils/DevBenchUx.h"
#include "Utils/Format.h"

#include "RE/B/BSGeometry.h"
#include "RE/B/BSLeafAnimNode.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <string_view>

using namespace WindSettingsLimits;

namespace
{
	constexpr uint32_t kNearTransientFieldMask = 1u << 0u;
	constexpr uint32_t kMidTransientFieldMask = 1u << 1u;
	constexpr uint32_t kFarTransientFieldMask = 1u << 2u;

	constexpr auto kTreeBendDescriptor = static_cast<uint32_t>(State::ExtraShaderDescriptors::TreeBend);

	bool IsExplicitTrunkGeometry(const RE::BSGeometry* a_geometry)
	{
		if (!a_geometry)
			return false;

		const char* geometryName = a_geometry->name.c_str();
		if (!geometryName)
			return false;

		constexpr std::string_view kOverlayPrefix = "OS_TRUNK";
		const std::string_view name(geometryName);
		return Util::IEquals(name, "trunk") || (name.size() >= kOverlayPrefix.size() && Util::IEquals(name.substr(0, kOverlayPrefix.size()), kOverlayPrefix));
	}

	bool IsExplicitTreeLeavesGeometry(const RE::BSGeometry* a_geometry)
	{
		if (!a_geometry)
			return false;

		const char* geometryName = a_geometry->name.c_str();
		return geometryName && Util::IEquals(geometryName, "leaves") &&
		       netimmerse_cast<RE::BSLeafAnimNode*>(a_geometry->parent);
	}

	bool IsTreeGeometry(const RE::BSGeometry* a_geometry)
	{
		return IsExplicitTrunkGeometry(a_geometry) || IsExplicitTreeLeavesGeometry(a_geometry);
	}

	bool SupportsTreeBend(const RE::BSShader& a_shader, uint32_t a_vertexDescriptor)
	{
		if (a_shader.shaderType == RE::BSShader::Type::Lighting) {
			const auto technique = SIE::ShaderCache::GetLightingTechnique(a_vertexDescriptor);
			return technique != SIE::ShaderCache::LightingShaderTechniques::LODObjects &&
			       technique != SIE::ShaderCache::LightingShaderTechniques::LODObjectHD;
		}

		return a_shader.shaderType == RE::BSShader::Type::Utility &&
		       (a_vertexDescriptor & static_cast<uint32_t>(SIE::ShaderCache::UtilityShaderFlags::LodObject)) == 0;
	}

	uint32_t GetRenderPassVertexDescriptor(const RE::BSRenderPass& a_pass)
	{
		constexpr uint32_t kLightingTechniqueStart = 0x4800002D;
		if (a_pass.shader && a_pass.shader->shaderType == RE::BSShader::Type::Lighting && a_pass.passEnum >= kLightingTechniqueStart)
			return a_pass.passEnum - kLightingTechniqueStart;
		return a_pass.passEnum;
	}

	bool IsTreeRenderPass(const RE::BSRenderPass* a_pass)
	{
		if (!a_pass || !a_pass->shader || !a_pass->geometry)
			return false;

		const auto shaderType = a_pass->shader->shaderType.get();
		return (shaderType == RE::BSShader::Type::Lighting || shaderType == RE::BSShader::Type::Utility) &&
		       IsTreeGeometry(a_pass->geometry);
	}
}

Wind::Wind()
{
	windEffects.emplace_back(std::make_unique<FusRoDahWind>());
	windEffects.emplace_back(std::make_unique<DragonWind>());
	windEffects.emplace_back(std::make_unique<SpellShoutWindRouter>());
	windEffects.emplace_back(std::make_unique<ProjectileMagicWindRouter>());
	windEffects.emplace_back(std::make_unique<ExplosionWindRouter>());
	windEffects.emplace_back(std::make_unique<StormCallWindRouter>());
	windEffects.emplace_back(std::make_unique<WeaponThrowVRWind>());
	windEffects.emplace_back(std::make_unique<HeavyImpactWindRouter>());
}

void Wind::SanitizeSettings(Settings& a_settings)
{
	const Settings defaults{};
	a_settings.trunkWindBendSensitivity = Util::ClampFinite(a_settings.trunkWindBendSensitivity,
		kTrunkWindSensitivityMin, kTrunkWindSensitivityMax, defaults.trunkWindBendSensitivity);
	a_settings.treeLeafBaseWindFlutterGain = Util::ClampFinite(a_settings.treeLeafBaseWindFlutterGain,
		kTreeLeafBaseWindFlutterGainMin, kTreeLeafBaseWindFlutterGainMax, defaults.treeLeafBaseWindFlutterGain);
	a_settings.treeWindGustScale = Util::ClampFinite(a_settings.treeWindGustScale,
		kTreeWindGustScaleMin, kTreeWindGustScaleMax, defaults.treeWindGustScale);
	a_settings.treeWindGustSoftLimit = Util::ClampFinite(a_settings.treeWindGustSoftLimit,
		kTreeWindGustSoftLimitMin, kTreeWindGustSoftLimitMax, defaults.treeWindGustSoftLimit);
	a_settings.treeWindSpringFrequency = Util::ClampFinite(a_settings.treeWindSpringFrequency,
		kTreeWindSpringFrequencyMin, kTreeWindSpringFrequencyMax, defaults.treeWindSpringFrequency);
	a_settings.treeWindSpringDamping = Util::ClampFinite(a_settings.treeWindSpringDamping,
		kTreeWindSpringDampingMin, kTreeWindSpringDampingMax, defaults.treeWindSpringDamping);
	a_settings.treeTransientSpringFrequency = Util::ClampFinite(a_settings.treeTransientSpringFrequency,
		kTreeTransientSpringFrequencyMin, kTreeTransientSpringFrequencyMax, defaults.treeTransientSpringFrequency);
	a_settings.treeTransientSpringDamping = Util::ClampFinite(a_settings.treeTransientSpringDamping,
		kTreeTransientSpringDampingMin, kTreeTransientSpringDampingMax, defaults.treeTransientSpringDamping);
	a_settings.windFieldGustScale = Util::ClampFinite(a_settings.windFieldGustScale,
		kWindFieldGustScaleMin, kWindFieldGustScaleMax, defaults.windFieldGustScale);
	a_settings.windFieldGustCrosswindScale = Util::ClampFinite(a_settings.windFieldGustCrosswindScale,
		kWindFieldGustCrosswindScaleMin, kWindFieldGustCrosswindScaleMax, defaults.windFieldGustCrosswindScale);
	a_settings.windFieldGustAmplitude = Util::ClampFinite(a_settings.windFieldGustAmplitude,
		kWindFieldGustAmplitudeMin, kWindFieldGustAmplitudeMax, defaults.windFieldGustAmplitude);
	a_settings.windFieldGustAdvectionMultiplier = Util::ClampFinite(a_settings.windFieldGustAdvectionMultiplier,
		kWindFieldGustAdvectionMultiplierMin, kWindFieldGustAdvectionMultiplierMax, defaults.windFieldGustAdvectionMultiplier);
	a_settings.windFieldGustCoverage = Util::ClampFinite(a_settings.windFieldGustCoverage,
		kWindFieldGustCoverageMin, kWindFieldGustCoverageMax, defaults.windFieldGustCoverage);
	a_settings.windFieldStormStrength = Util::ClampFinite(a_settings.windFieldStormStrength,
		kWindFieldStormStrengthMin, kWindFieldStormStrengthMax, defaults.windFieldStormStrength);
	a_settings.windFieldGustEdgeSoftness = Util::ClampFinite(a_settings.windFieldGustEdgeSoftness,
		kWindFieldGustEdgeSoftnessMin, kWindFieldGustEdgeSoftnessMax, defaults.windFieldGustEdgeSoftness);
	a_settings.windFieldGustDistortionStrength = Util::ClampFinite(a_settings.windFieldGustDistortionStrength,
		kWindFieldGustDistortionStrengthMin, kWindFieldGustDistortionStrengthMax, defaults.windFieldGustDistortionStrength);
	a_settings.windFieldGustDistortionScale = Util::ClampFinite(a_settings.windFieldGustDistortionScale,
		kWindFieldGustDistortionScaleMin, kWindFieldGustDistortionScaleMax, defaults.windFieldGustDistortionScale);
	a_settings.windFieldGustDistortionSpeed = Util::ClampFinite(a_settings.windFieldGustDistortionSpeed,
		kWindFieldGustDistortionSpeedMin, kWindFieldGustDistortionSpeedMax, defaults.windFieldGustDistortionSpeed);
	for (uint32_t index = 0; index < a_settings.windFieldGustAdvectionResponse.size(); ++index)
		a_settings.windFieldGustAdvectionResponse[index] = Util::ClampFinite(
			a_settings.windFieldGustAdvectionResponse[index], kWindResponseMin, kWindResponseMax,
			defaults.windFieldGustAdvectionResponse[index]);
	a_settings.windFieldDirectionTransitionDuration = Util::ClampFinite(a_settings.windFieldDirectionTransitionDuration,
		kWindFieldDirectionTransitionDurationMin, kWindFieldDirectionTransitionDurationMax,
		defaults.windFieldDirectionTransitionDuration);
	a_settings.grassTransientFlutterStrength = Util::ClampFinite(a_settings.grassTransientFlutterStrength,
		kGrassTransientFlutterStrengthMin, kGrassTransientFlutterStrengthMax,
		defaults.grassTransientFlutterStrength);
	a_settings.grassTransientFlutterFrequency = Util::ClampFinite(a_settings.grassTransientFlutterFrequency,
		kGrassTransientFlutterFrequencyMin, kGrassTransientFlutterFrequencyMax,
		defaults.grassTransientFlutterFrequency);
	a_settings.stormWindShiftTurbulence = Util::ClampFinite(a_settings.stormWindShiftTurbulence,
		kStormWindShiftTurbulenceMin, kStormWindShiftTurbulenceMax, defaults.stormWindShiftTurbulence);
	a_settings.stormWindShiftTurnChance = Util::ClampFinite(a_settings.stormWindShiftTurnChance,
		kStormWindShiftTurnChanceMin, kStormWindShiftTurnChanceMax, defaults.stormWindShiftTurnChance);
	a_settings.stormWindShiftMaxAngle = Util::ClampFinite(a_settings.stormWindShiftMaxAngle,
		kStormWindShiftMaxAngleMin, kStormWindShiftMaxAngleMax, defaults.stormWindShiftMaxAngle);
	a_settings.stormWindShiftSnapMix = Util::ClampFinite(a_settings.stormWindShiftSnapMix,
		kStormWindShiftSnapMixMin, kStormWindShiftSnapMixMax, defaults.stormWindShiftSnapMix);
	a_settings.stormWindShiftLulls = Util::ClampFinite(a_settings.stormWindShiftLulls,
		kStormWindShiftLullsMin, kStormWindShiftLullsMax, defaults.stormWindShiftLulls);
	a_settings.stormWindShiftFoliageLag = Util::ClampFinite(a_settings.stormWindShiftFoliageLag,
		kStormWindShiftFoliageLagMin, kStormWindShiftFoliageLagMax, defaults.stormWindShiftFoliageLag);
	a_settings.precipitationGust = Util::ClampFinite(a_settings.precipitationGust,
		kPrecipitationGustMin, kPrecipitationGustMax, defaults.precipitationGust);
	SanitizeGrassWindSettings(a_settings);
}

uint32_t Wind::GetTransientFieldMask() const
{
	return kNearTransientFieldMask |
	       (settings.processMidRangeTransients ? kMidTransientFieldMask : 0u) |
	       (settings.processFarRangeTransients ? kFarTransientFieldMask : 0u);
}

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	Wind::Settings::GrassWindSpringQualityRange,
	textureSize,
	maxDistance)

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	Wind::Settings,
	enableTrunkBend,
	overrideTrunkWindIntensity,
	trunkWindIntensityOverride,
	trunkWindBendSensitivity,
	treeLeafBaseWindFlutterGain,
	treeWindGustScale,
	treeWindGustSoftLimit,
	treeWindSpringFrequency,
	treeWindSpringDamping,
	treeTransientSpringFrequency,
	treeTransientSpringDamping,
	windFieldGustScale,
	windFieldGustCrosswindScale,
	windFieldGustAmplitude,
	windFieldGustAdvectionMultiplier,
	windFieldGustAdvectionResponse,
	windFieldGustCoverage,
	windFieldStormStrength,
	windFieldGustEdgeSoftness,
	enableWindFieldGustDistortion,
	windFieldGustDistortionStrength,
	windFieldGustDistortionScale,
	windFieldGustDistortionSpeed,
	windFieldDirectionTransitionDuration,
	processMidRangeTransients,
	processFarRangeTransients,
	grassTransientBendStrength,
	grassTransientFlutterHalfLife,
	grassTransientFlutterStrength,
	grassTransientFlutterFrequency,
	enableAmbientGrassWind,
	enableGrassWindSpring,
	enableGrassWindSpringBend,
	grassWindResponse,
	grassWindSensitivity,
	grassWindMaximumTilt,
	grassWindCompressionToBend,
	grassWindSpringFrequency,
	grassWindSpringDamping,
	grassWindSpringQuality,
	grassWindFlutterStrength,
	grassWindFlutterFrequency,
	grassWindFlutterGustInfluence,
	grassWindFlutterWaveScale,
	grassWindFlutterAmplitudeResponse,
	grassWindStormRipple,
	grassWindStormWaveSpeed,
	grassWindStormWaveVariation,
	enableStormWindShifts,
	stormWindShiftTurbulence,
	stormWindShiftTurnChance,
	stormWindShiftMaxAngle,
	stormWindShiftSnapMix,
	stormWindShiftLulls,
	stormWindShiftFoliageLag,
	precipitationGust)

void Wind::SetTreeWindTestEnabled(bool a_enabled)
{
	if (runtimeState.treeWindTest.enabled == a_enabled)
		return;

	if (a_enabled) {
		runtimeState.treeWindTest.speed = Util::ClampFinite(windFieldSelectedSpeed, 0.0f, 2.0f, 1.0f);
		runtimeState.treeWindTest.gustScale = Util::ClampFinite(windFieldTuning.gustScale,
			kWindFieldGustScaleMin, kWindFieldGustScaleMax, settings.windFieldGustScale);
		runtimeState.treeWindTest.gustAmplitude = Util::ClampFinite(windFieldTuning.gustAmplitude,
			kWindFieldGustAmplitudeMin, kWindFieldTestGustAmplitudeMax, settings.windFieldGustAmplitude);
		runtimeState.treeWindTest.gustAdvectionMultiplier = Util::ClampFinite(
			windFieldTuning.gustAdvectionMultiplier,
			kWindFieldGustAdvectionMultiplierMin, kWindFieldGustAdvectionMultiplierMax, settings.windFieldGustAdvectionMultiplier);
	}
	runtimeState.treeWindTest.enabled = a_enabled;
}

json Wind::GetDiagnostics()
{
	const auto [universalOverrideEnabled, universalValues] = TreeWindPatcher::GetUniversalOverride();
	json effectDiagnostics = json::object();
	for (const auto& effect : windEffects)
		effect->AppendDiagnostics(effectDiagnostics[std::string(effect->GetId())]);
	return json{
		{ "windEffects", std::move(effectDiagnostics) },
		{ "windStorminess", windStorminess },
		{ "windFieldStormStrength", settings.windFieldStormStrength },
		{ "grassWindStormRipple", settings.grassWindStormRipple },
		{ "grassWindStormWaveSpeed", settings.grassWindStormWaveSpeed },
		{ "grassWindStormWaveVariation", settings.grassWindStormWaveVariation },
		{ "stormWindShift", {
								{ "enabled", settings.enableStormWindShifts },
								{ "angleDegrees", DirectX::XMConvertToDegrees(windShiftRaw.angle) },
								{ "speedScale", windShiftRaw.speedScale },
								{ "turn", windShiftRaw.turn },
							} },
		{ "precipitationGust", settings.precipitationGust },
		{ "windGustCoverageContrastLow", windFieldTuning.contrastLow },
		{ "windGustCoverageContrastHigh", windFieldTuning.contrastHigh },
		{ "windGustAmplitude", windFieldTuning.gustAmplitude },
		{ "treeWindRuleCount", TreeWindPatcher::GetRuleCount() },
		{ "treeWindUnsavedRuleCount", TreeWindPatcher::GetUnsavedRuleCount() },
		{ "treeWindConflictingFiles", TreeWindPatcher::GetConflictingFiles() },
		{ "treeWindTestEnabled", runtimeState.treeWindTest.enabled },
		{ "treeWindTestSpeed", runtimeState.treeWindTest.speed },
		{ "treeWindTestGustScale", runtimeState.treeWindTest.gustScale },
		{ "treeWindTestGustAmplitude", runtimeState.treeWindTest.gustAmplitude },
		{ "treeWindTestGustAdvectionMultiplier", runtimeState.treeWindTest.gustAdvectionMultiplier },
		{ "treeWindGustScale", settings.treeWindGustScale },
		{ "treeWindGustSoftLimit", settings.treeWindGustSoftLimit },
		{ "treeWindSpringFrequency", settings.treeWindSpringFrequency },
		{ "treeWindSpringDamping", settings.treeWindSpringDamping },
		{ "treeTransientSpringFrequency", settings.treeTransientSpringFrequency },
		{ "treeTransientSpringDamping", settings.treeTransientSpringDamping },
		{ "processMidRangeTransients", settings.processMidRangeTransients },
		{ "processFarRangeTransients", settings.processFarRangeTransients },
		{ "grassTransientBendStrength", settings.grassTransientBendStrength },
		{ "grassTransientFlutterHalfLife", settings.grassTransientFlutterHalfLife },
		{ "grassTransientFlutterStrength", settings.grassTransientFlutterStrength },
		{ "grassTransientFlutterFrequency", settings.grassTransientFlutterFrequency },
		{ "universalTreeResponseOverride", universalOverrideEnabled },
		{ "universalTreeResponse", {
									   { "bendSensitivity", universalValues.bend },
									   { "leafAmbientSensitivity", universalValues.leafAmbient },
									   { "upperBendRange", universalValues.upperBendRange },
									   { "maximumDisplacementPercent", universalValues.maximumDisplacementPercent },
									   { "trunkGustInfluence", universalValues.trunkGustInfluence },
									   { "leafGustInfluence", universalValues.leafGustInfluence },
									   { "transientWindInfluence", universalValues.transientWindInfluence },
									   { "leafTransientWindInfluence", universalValues.leafTransientWindInfluence },
									   { "leafTransientFlutterMaximum", universalValues.leafTransientFlutterMaximum },
									   { "transientMaximumBendMultiplier", universalValues.transientMaximumBendMultiplier },
								   } },
		{ "treeLeafBaseWindFlutterGain", settings.treeLeafBaseWindFlutterGain },
	};
}

void Wind::RegisterUxActions()
{
	FEATURE_COMMAND("setStormResponse",
		"Set how weather storminess shapes wind. Optional args: strength (0-1, 0 disables storm gusts) and grassRipple (0-1, share of grass ambient flutter left in a full storm).",
		[](Feature* feature, const json& args) {
			auto* wind = static_cast<Wind*>(feature);
			if (args.contains("strength") && args["strength"].is_number())
				wind->settings.windFieldStormStrength = Util::ClampFinite(args["strength"].get<float>(),
					kWindFieldStormStrengthMin, kWindFieldStormStrengthMax, wind->settings.windFieldStormStrength);
			if (args.contains("grassRipple") && args["grassRipple"].is_number())
				wind->settings.grassWindStormRipple = Util::ClampFinite(args["grassRipple"].get<float>(),
					kGrassWindStormRippleMin, kGrassWindStormRippleMax, wind->settings.grassWindStormRipple);
		});
	FEATURE_COMMAND("setGrassTransientBendStrength",
		"Set grass transient bend strength from 0 to 180 degrees per unit, independently of ambient bending. Args: strength (number).",
		[](Feature* feature, const json& args) {
			if (!args.contains("strength") || !args["strength"].is_number())
				return;
			auto* wind = static_cast<Wind*>(feature);
			wind->settings.grassTransientBendStrength = Util::ClampFinite(
				args["strength"].get<float>(), kGrassWindResponseMin, kGrassWindResponseMax,
				wind->settings.grassTransientBendStrength);
		});
	FEATURE_COMMAND("setGrassTransientFlutterHalfLife",
		"Set grass impulse flutter decay half-life from 0.01 to 2 seconds. Args: halfLife (number).",
		[](Feature* feature, const json& args) {
			if (!args.contains("halfLife") || !args["halfLife"].is_number())
				return;
			auto* wind = static_cast<Wind*>(feature);
			wind->settings.grassTransientFlutterHalfLife = Util::ClampFinite(
				args["halfLife"].get<float>(), kGrassTransientFlutterHalfLifeMin, kGrassTransientFlutterHalfLifeMax,
				wind->settings.grassTransientFlutterHalfLife);
		});
	FEATURE_COMMAND("setGrassTransientFlutterStrength",
		"Set the additive grass impulse flutter strength from 0 to 2. Args: strength (number). Zero disables the extra oscillation without changing spring bending.",
		[](Feature* feature, const json& args) {
			if (!args.contains("strength") || !args["strength"].is_number())
				return;
			auto* wind = static_cast<Wind*>(feature);
			wind->settings.grassTransientFlutterStrength = Util::ClampFinite(
				args["strength"].get<float>(), kGrassTransientFlutterStrengthMin,
				kGrassTransientFlutterStrengthMax, wind->settings.grassTransientFlutterStrength);
		});
	FEATURE_COMMAND("setGrassTransientFlutterFrequency",
		"Set the additive grass impulse flutter frequency from 0.25 to 12 Hz. Args: frequency (number).",
		[](Feature* feature, const json& args) {
			if (!args.contains("frequency") || !args["frequency"].is_number())
				return;
			auto* wind = static_cast<Wind*>(feature);
			wind->settings.grassTransientFlutterFrequency = Util::ClampFinite(
				args["frequency"].get<float>(), kGrassTransientFlutterFrequencyMin,
				kGrassTransientFlutterFrequencyMax, wind->settings.grassTransientFlutterFrequency);
		});
	FEATURE_COMMAND("setUniversalTreeResponse",
		"Set the runtime-only response used for every tree. All response params and enabled are optional.",
		[](Feature*, const json& args) {
			const auto currentOverride = TreeWindPatcher::GetUniversalOverride();
			auto enabled = currentOverride.first;
			auto values = currentOverride.second;
			if (args.contains("enabled") && args["enabled"].is_boolean())
				enabled = args["enabled"].get<bool>();
			if (args.contains("bendSensitivity") && args["bendSensitivity"].is_number())
				values.bend = args["bendSensitivity"].get<float>();
			if (args.contains("leafAmbientSensitivity") && args["leafAmbientSensitivity"].is_number())
				values.leafAmbient = args["leafAmbientSensitivity"].get<float>();
			if (args.contains("upperBendRange") && args["upperBendRange"].is_number())
				values.upperBendRange = args["upperBendRange"].get<float>();
			if (args.contains("maximumDisplacementPercent") && args["maximumDisplacementPercent"].is_number())
				values.maximumDisplacementPercent = args["maximumDisplacementPercent"].get<float>();
			if (args.contains("trunkGustInfluence") && args["trunkGustInfluence"].is_number())
				values.trunkGustInfluence = args["trunkGustInfluence"].get<float>();
			if (args.contains("leafGustInfluence") && args["leafGustInfluence"].is_number())
				values.leafGustInfluence = args["leafGustInfluence"].get<float>();
			if (args.contains("transientWindInfluence") && args["transientWindInfluence"].is_number())
				values.transientWindInfluence = args["transientWindInfluence"].get<float>();
			if (args.contains("leafTransientWindInfluence") && args["leafTransientWindInfluence"].is_number())
				values.leafTransientWindInfluence = args["leafTransientWindInfluence"].get<float>();
			if (args.contains("leafTransientFlutterMaximum") && args["leafTransientFlutterMaximum"].is_number())
				values.leafTransientFlutterMaximum = args["leafTransientFlutterMaximum"].get<float>();
			if (args.contains("transientMaximumBendMultiplier") && args["transientMaximumBendMultiplier"].is_number())
				values.transientMaximumBendMultiplier = args["transientMaximumBendMultiplier"].get<float>();
			TreeWindPatcher::SetUniversalOverride(enabled, values);
		});
	FEATURE_COMMAND("setTreeWindRule",
		"Apply live per-model tree wind tuning. Params: mesh (string), bendSensitivity and leafAmbientSensitivity (0-4), "
		"upperBendRange (5-100), maximumDisplacementPercent (0-10), trunkGustInfluence and leafGustInfluence (0-2), "
		"transientWindInfluence, leafTransientWindInfluence, "
		"leafTransientFlutterMaximum (0-20), and transientMaximumBendMultiplier (0-5).",
		[](Feature*, const json& args) {
			if (!args.contains("mesh") || !args["mesh"].is_string() ||
				!args.contains("bendSensitivity") || !args["bendSensitivity"].is_number() ||
				!args.contains("leafAmbientSensitivity") || !args["leafAmbientSensitivity"].is_number() ||
				!args.contains("upperBendRange") || !args["upperBendRange"].is_number() ||
				!args.contains("maximumDisplacementPercent") || !args["maximumDisplacementPercent"].is_number() ||
				!args.contains("trunkGustInfluence") || !args["trunkGustInfluence"].is_number() ||
				!args.contains("leafGustInfluence") || !args["leafGustInfluence"].is_number() ||
				!args.contains("transientWindInfluence") || !args["transientWindInfluence"].is_number() ||
				!args.contains("leafTransientWindInfluence") || !args["leafTransientWindInfluence"].is_number() ||
				!args.contains("leafTransientFlutterMaximum") || !args["leafTransientFlutterMaximum"].is_number() ||
				!args.contains("transientMaximumBendMultiplier") || !args["transientMaximumBendMultiplier"].is_number()) {
				logger::warn("[TreeWindPatcher] Devbench setTreeWindRule received invalid arguments");
				return;
			}
			if (!TreeWindPatcher::SetRule(args["mesh"].get<std::string>(), args["bendSensitivity"].get<float>(),
					args["leafAmbientSensitivity"].get<float>(), args["upperBendRange"].get<float>(),
					args["maximumDisplacementPercent"].get<float>(), args["trunkGustInfluence"].get<float>(),
					args["leafGustInfluence"].get<float>(), args["transientWindInfluence"].get<float>(),
					args["leafTransientWindInfluence"].get<float>(),
					args["leafTransientFlutterMaximum"].get<float>(),
					args["transientMaximumBendMultiplier"].get<float>())) {
				logger::warn("[TreeWindPatcher] Devbench setTreeWindRule did not match mesh {}", args["mesh"].get<std::string>());
			}
		});
	FEATURE_COMMAND("setTreeBendEnabled", "Enable or disable the tree-bending render path for one mesh, retaining its saved sensitivity and normal TreeAnim animation. Required args: mesh (string), enabled (boolean). Disabled meshes remain excluded under Global Override.",
		[](Feature*, const json& args) {
			if (!args.contains("mesh") || !args["mesh"].is_string() ||
				!args.contains("enabled") || !args["enabled"].is_boolean()) {
				logger::warn("[TreeWindPatcher] Devbench setTreeBendEnabled received invalid arguments");
				return;
			}
			if (!TreeWindPatcher::SetBendEnabled(args["mesh"].get<std::string>(), args["enabled"].get<bool>()))
				logger::warn("[TreeWindPatcher] Devbench setTreeBendEnabled did not match mesh {}", args["mesh"].get<std::string>());
		});
	FEATURE_COMMAND("saveTreeWindRules", "Write changed tree response values to each tree's last-scanned source JSON.",
		[](Feature*, const json&) {
			const auto result = TreeWindPatcher::SaveRules();
			if (!result.success)
				logger::error("[TreeWindPatcher] Devbench save failed: {}", result.error);
		});
	FEATURE_COMMAND("revertTreeWindRules", "Revert live tree wind edits made since the JSON was loaded or saved.",
		[](Feature*, const json&) { TreeWindPatcher::RevertUnsavedChanges(); });
	FEATURE_COMMAND("setTreeWindTestConditions",
		"Set runtime-only tree wind test conditions. Optional params: enabled (boolean), speed (0-2), gustScale (128-16384), gustAmplitude (0-1.75), gustAdvectionMultiplier (0-8).",
		[](Feature* feature, const json& args) {
			auto* utility = static_cast<Wind*>(feature);
			if (args.contains("enabled") && args["enabled"].is_boolean())
				utility->SetTreeWindTestEnabled(args["enabled"].get<bool>());
			if (args.contains("speed") && args["speed"].is_number())
				utility->runtimeState.treeWindTest.speed = Util::ClampFinite(args["speed"].get<float>(), 0.0f, 2.0f, utility->runtimeState.treeWindTest.speed);
			if (args.contains("gustScale") && args["gustScale"].is_number())
				utility->runtimeState.treeWindTest.gustScale = Util::ClampFinite(args["gustScale"].get<float>(),
					kWindFieldGustScaleMin, kWindFieldGustScaleMax, utility->runtimeState.treeWindTest.gustScale);
			if (args.contains("gustAmplitude") && args["gustAmplitude"].is_number())
				utility->runtimeState.treeWindTest.gustAmplitude = Util::ClampFinite(args["gustAmplitude"].get<float>(),
					kWindFieldGustAmplitudeMin, kWindFieldTestGustAmplitudeMax, utility->runtimeState.treeWindTest.gustAmplitude);
			if (args.contains("gustAdvectionMultiplier") && args["gustAdvectionMultiplier"].is_number())
				utility->runtimeState.treeWindTest.gustAdvectionMultiplier = Util::ClampFinite(args["gustAdvectionMultiplier"].get<float>(),
					kWindFieldGustAdvectionMultiplierMin, kWindFieldGustAdvectionMultiplierMax,
					utility->runtimeState.treeWindTest.gustAdvectionMultiplier);
		});
	FEATURE_QUERY("treeWindRules",
		"Search live tree wind rules. Params: search (string, optional), offset (integer, default 0), limit (integer, 1-500, default 100).",
		([](const Feature*, const json& args) -> json {
			const std::string search = Util::FixFilePath(args.value("search", std::string{}));
			const std::size_t offset = static_cast<std::size_t>(std::max(args.value("offset", 0), 0));
			const std::size_t limit = static_cast<std::size_t>(std::clamp(args.value("limit", 100), 1, 500));
			json matches = json::array();
			std::size_t matchIndex = 0;
			std::size_t totalMatches = 0;
			for (std::size_t index = 0; index < TreeWindPatcher::GetRuleCount(); ++index) {
				const auto rule = TreeWindPatcher::GetRule(index);
				if (!search.empty() && rule.mesh.find(search) == std::string_view::npos)
					continue;
				if (matchIndex++ >= offset && matches.size() < limit) {
					matches.push_back({
						{ "mesh", rule.mesh },
						{ "bendEnabled", rule.bendEnabled },
						{ "bendSensitivity", rule.bend },
						{ "leafAmbientSensitivity", rule.leafAmbient },
						{ "upperBendRange", rule.upperBendRange },
						{ "maximumDisplacementPercent", rule.maximumDisplacementPercent },
						{ "trunkGustInfluence", rule.trunkGustInfluence },
						{ "leafGustInfluence", rule.leafGustInfluence },
						{ "transientWindInfluence", rule.transientWindInfluence },
						{ "leafTransientWindInfluence", rule.leafTransientWindInfluence },
						{ "leafTransientFlutterMaximum", rule.leafTransientFlutterMaximum },
						{ "transientMaximumBendMultiplier", rule.transientMaximumBendMultiplier },
						{ "unsaved", rule.unsaved },
					});
				}
				++totalMatches;
			}
			return json{
				{ "totalRules", TreeWindPatcher::GetRuleCount() },
				{ "totalMatches", totalMatches },
				{ "unsavedRules", TreeWindPatcher::GetUnsavedRuleCount() },
				{ "rules", std::move(matches) },
			};
		}));
}

json Wind::GetRuntimeFlags()
{
	const bool universalOverrideEnabled = TreeWindPatcher::GetUniversalOverride().first;
	return json{
		{ "VisualizeWindField", runtimeState.visualizeWindField },
		{ "WindFieldUseRealSpeed", runtimeState.windFieldUseRealSpeed },
		{ "WindFieldUseRealDirection", runtimeState.windFieldUseRealDirection },
		{ "TreeWindTestOverride", runtimeState.treeWindTest.enabled },
		{ "UniversalTreeResponseOverride", universalOverrideEnabled },
	};
}

bool Wind::SetRuntimeFlag(std::string_view a_name, bool a_value)
{
	if (a_name == "VisualizeWindField") {
		runtimeState.visualizeWindField = a_value;
		return true;
	}
	if (a_name == "WindFieldUseRealSpeed") {
		runtimeState.windFieldUseRealSpeed = a_value;
		return true;
	}
	if (a_name == "WindFieldUseRealDirection") {
		runtimeState.windFieldUseRealDirection = a_value;
		return true;
	}
	if (a_name == "TreeWindTestOverride") {
		SetTreeWindTestEnabled(a_value);
		return true;
	}
	if (a_name == "UniversalTreeResponseOverride") {
		const auto [enabled, values] = TreeWindPatcher::GetUniversalOverride();
		(void)enabled;
		TreeWindPatcher::SetUniversalOverride(a_value, values);
		return true;
	}
	return false;
}

void Wind::LoadSettings(json& o_json)
{
	const Settings defaults{};
	settings = o_json;
	if (!o_json.contains("windFieldGustCrosswindScale")) {
		const float legacyGustScale = Util::ClampFinite(settings.windFieldGustScale,
			kWindFieldGustScaleMin, kWindFieldGustScaleMax, defaults.windFieldGustScale);
		settings.windFieldGustCrosswindScale = legacyGustScale * WindField::WindTuning{}.frontAspectRatio;
	}
	if (!o_json.contains("grassWindSpringQuality")) {
		if (o_json.contains("grassWindSpringTextureSize") && o_json["grassWindSpringTextureSize"].is_number_unsigned()) {
			const auto legacyTextureSize = o_json["grassWindSpringTextureSize"].get<uint32_t>();
			for (auto& range : settings.grassWindSpringQuality)
				range.textureSize = legacyTextureSize;
		}
		if (o_json.contains("grassWindSpringWorldSize") && o_json["grassWindSpringWorldSize"].is_number()) {
			const float legacyWorldSize = o_json["grassWindSpringWorldSize"].get<float>();
			if (std::isfinite(legacyWorldSize))
				settings.grassWindSpringQuality.back().maxDistance = legacyWorldSize * 0.5f;
		}
	}
	if (!o_json.contains("grassWindSpringFrequency") && o_json.contains("grassWindSpringLag") &&
		o_json["grassWindSpringLag"].is_number()) {
		const float legacyLag = std::max(o_json["grassWindSpringLag"].get<float>(), 0.01f);
		settings.grassWindSpringFrequency = 0.25f / legacyLag;
	}
	if (!o_json.contains("grassWindSpringDamping"))
		settings.grassWindSpringDamping = defaults.grassWindSpringDamping;
	if (!o_json.contains("treeLeafBaseWindFlutterGain")) {
		if (o_json.contains("treeLeafWindSensitivity") && o_json["treeLeafWindSensitivity"].is_number())
			settings.treeLeafBaseWindFlutterGain =
				o_json["treeLeafWindSensitivity"].get<float>() * defaults.treeLeafBaseWindFlutterGain;
		else if (o_json.contains("treeLeafAmbientSensitivity") && o_json["treeLeafAmbientSensitivity"].is_number())
			settings.treeLeafBaseWindFlutterGain =
				o_json["treeLeafAmbientSensitivity"].get<float>() * defaults.treeLeafBaseWindFlutterGain;
	}
	const auto windEffectSettings = o_json.find("windEffects");
	const bool hasWindEffectSettings = windEffectSettings != o_json.end() && windEffectSettings->is_object();
	const json emptyEffectSettings = json::object();
	for (auto& effect : windEffects) {
		const std::string effectId(effect->GetId());
		if (hasWindEffectSettings) {
			const auto effectSettings = windEffectSettings->find(effectId);
			effect->LoadSettings(effectSettings != windEffectSettings->end() && effectSettings->is_object() ?
									 *effectSettings :
									 emptyEffectSettings);
		} else {
			effect->LoadSettings(o_json);
		}
	}
	SanitizeSettings(settings);
}

void Wind::SaveSettings(json& o_json)
{
	SanitizeSettings(settings);
	o_json = settings;
	json windEffectSettings = json::object();
	for (const auto& effect : windEffects) {
		json effectSettings;
		effect->SaveSettings(effectSettings);
		windEffectSettings[std::string(effect->GetId())] = std::move(effectSettings);
	}
	o_json["windEffects"] = std::move(windEffectSettings);
}

void Wind::RestoreDefaultSettings()
{
	settings = {};
	for (auto& effect : windEffects)
		effect->RestoreDefaultSettings();
	TreeWindPatcher::SetUniversalOverride(false, {});
}

void Wind::RestoreCurrentPageDefaultSettings()
{
	const Settings defaults{};
	switch (uiState.activeSettingsPage) {
	case SettingsPage::WindField:
		settings.windFieldGustScale = defaults.windFieldGustScale;
		settings.windFieldGustCrosswindScale = defaults.windFieldGustCrosswindScale;
		settings.windFieldGustAmplitude = defaults.windFieldGustAmplitude;
		settings.windFieldGustAdvectionMultiplier = defaults.windFieldGustAdvectionMultiplier;
		settings.windFieldGustAdvectionResponse = defaults.windFieldGustAdvectionResponse;
		settings.windFieldGustCoverage = defaults.windFieldGustCoverage;
		settings.windFieldStormStrength = defaults.windFieldStormStrength;
		settings.windFieldGustEdgeSoftness = defaults.windFieldGustEdgeSoftness;
		settings.enableWindFieldGustDistortion = defaults.enableWindFieldGustDistortion;
		settings.windFieldGustDistortionStrength = defaults.windFieldGustDistortionStrength;
		settings.windFieldGustDistortionScale = defaults.windFieldGustDistortionScale;
		settings.windFieldGustDistortionSpeed = defaults.windFieldGustDistortionSpeed;
		settings.windFieldDirectionTransitionDuration = defaults.windFieldDirectionTransitionDuration;
		settings.enableStormWindShifts = defaults.enableStormWindShifts;
		settings.stormWindShiftTurbulence = defaults.stormWindShiftTurbulence;
		settings.stormWindShiftTurnChance = defaults.stormWindShiftTurnChance;
		settings.stormWindShiftMaxAngle = defaults.stormWindShiftMaxAngle;
		settings.stormWindShiftSnapMix = defaults.stormWindShiftSnapMix;
		settings.stormWindShiftLulls = defaults.stormWindShiftLulls;
		settings.stormWindShiftFoliageLag = defaults.stormWindShiftFoliageLag;
		settings.precipitationGust = defaults.precipitationGust;
		break;
	case SettingsPage::WindEffects:
		settings.processMidRangeTransients = defaults.processMidRangeTransients;
		settings.processFarRangeTransients = defaults.processFarRangeTransients;
		if (uiState.activeWindEffectIndex < windEffects.size())
			windEffects[uiState.activeWindEffectIndex]->RestoreDefaultSettings();
		break;
	case SettingsPage::Trees:
		settings.enableTrunkBend = defaults.enableTrunkBend;
		settings.trunkWindBendSensitivity = defaults.trunkWindBendSensitivity;
		settings.treeLeafBaseWindFlutterGain = defaults.treeLeafBaseWindFlutterGain;
		settings.treeWindGustScale = defaults.treeWindGustScale;
		settings.treeWindGustSoftLimit = defaults.treeWindGustSoftLimit;
		settings.treeWindSpringFrequency = defaults.treeWindSpringFrequency;
		settings.treeWindSpringDamping = defaults.treeWindSpringDamping;
		settings.treeTransientSpringFrequency = defaults.treeTransientSpringFrequency;
		settings.treeTransientSpringDamping = defaults.treeTransientSpringDamping;
		break;
	case SettingsPage::TreeMeshes:
		TreeWindPatcher::RevertUnsavedChanges();
		TreeWindPatcher::SetUniversalOverride(false, {});
		break;
	case SettingsPage::Grass:
		ResetGrassWindSettings();
		break;
	}
}

std::vector<std::string> Wind::GetCurrentPageSettingKeys() const
{
	static constexpr std::array<std::string_view, 21> windFieldKeys{
		"windFieldGustScale",
		"windFieldGustCrosswindScale",
		"windFieldGustAmplitude",
		"windFieldGustAdvectionMultiplier",
		"windFieldGustAdvectionResponse",
		"windFieldGustCoverage",
		"windFieldStormStrength",
		"windFieldGustEdgeSoftness",
		"enableWindFieldGustDistortion",
		"windFieldGustDistortionStrength",
		"windFieldGustDistortionScale",
		"windFieldGustDistortionSpeed",
		"windFieldDirectionTransitionDuration",
		"enableStormWindShifts",
		"stormWindShiftTurbulence",
		"stormWindShiftTurnChance",
		"stormWindShiftMaxAngle",
		"stormWindShiftSnapMix",
		"stormWindShiftLulls",
		"stormWindShiftFoliageLag",
		"precipitationGust"
	};
	static constexpr std::array<std::string_view, 3> windEffectKeys{
		"processMidRangeTransients",
		"processFarRangeTransients",
		"windEffects"
	};
	static constexpr std::array<std::string_view, 9> treeKeys{
		"enableTrunkBend",
		"trunkWindBendSensitivity",
		"treeLeafBaseWindFlutterGain",
		"treeWindGustScale",
		"treeWindGustSoftLimit",
		"treeWindSpringFrequency",
		"treeWindSpringDamping",
		"treeTransientSpringFrequency",
		"treeTransientSpringDamping"
	};
	static constexpr std::array<std::string_view, 24> grassKeys{
		"grassTransientBendStrength",
		"grassTransientFlutterHalfLife",
		"grassTransientFlutterStrength",
		"grassTransientFlutterFrequency",
		"overrideTrunkWindIntensity",
		"trunkWindIntensityOverride",
		"enableAmbientGrassWind",
		"enableGrassWindSpring",
		"enableGrassWindSpringBend",
		"grassWindResponse",
		"grassWindSensitivity",
		"grassWindMaximumTilt",
		"grassWindCompressionToBend",
		"grassWindSpringFrequency",
		"grassWindSpringDamping",
		"grassWindSpringQuality",
		"grassWindFlutterStrength",
		"grassWindFlutterFrequency",
		"grassWindFlutterGustInfluence",
		"grassWindFlutterWaveScale",
		"grassWindFlutterAmplitudeResponse",
		"grassWindStormRipple",
		"grassWindStormWaveSpeed",
		"grassWindStormWaveVariation"
	};

	switch (uiState.activeSettingsPage) {
	case SettingsPage::WindField:
		return { windFieldKeys.begin(), windFieldKeys.end() };
	case SettingsPage::WindEffects:
		return { windEffectKeys.begin(), windEffectKeys.end() };
	case SettingsPage::Trees:
		return { treeKeys.begin(), treeKeys.end() };
	case SettingsPage::TreeMeshes:
		return {};
	case SettingsPage::Grass:
		return { grassKeys.begin(), grassKeys.end() };
	}
	return {};
}

bool Wind::RestoreCurrentPageSavedSettings()
{
	if (uiState.activeSettingsPage == SettingsPage::TreeMeshes) {
		TreeWindPatcher::RevertUnsavedChanges();
		return true;
	}
	return Feature::RestoreCurrentPageSavedSettings();
}

bool Wind::ReapplyCurrentPageOverrideSettings()
{
	if (uiState.activeSettingsPage == SettingsPage::TreeMeshes) {
		TreeWindPatcher::RevertUnsavedChanges();
		TreeWindPatcher::SetUniversalOverride(false, {});
		return true;
	}
	return Feature::ReapplyCurrentPageOverrideSettings();
}

void Wind::SetupResources()
{
	SetupGrassWindResources();
	SetupTreeWindResources();
}

bool Wind::IsTreeBendRenderPass(const RE::BSRenderPass* a_pass) const
{
	if (!loaded || !settings.enableTrunkBend || !IsTreeRenderPass(a_pass) ||
		!SupportsTreeBend(*a_pass->shader, GetRenderPassVertexDescriptor(*a_pass)))
		return false;

	return true;
}

std::function<void()> Wind::OnRenderPassBegin(const RE::BSRenderPass* a_pass)
{
	if (auto restore = BeginPrecipitationPass(a_pass))
		return restore;
	auto* state = globals::state;
	if (!state || !IsTreeBendRenderPass(a_pass))
		return nullptr;

	auto& permutationData = state->permutationData;
	const auto previous = permutationData;

	const auto sensitivities = TreeWindPatcher::GetSensitivities(a_pass->geometry);
	if (!sensitivities.bendEnabled)
		return nullptr;
	permutationData.ExtraShaderDescriptor |= kTreeBendDescriptor;
	permutationData.TreeBendModelSensitivity = sensitivities.bend;
	permutationData.TreeLeafModelSensitivity = sensitivities.leafAmbient;
	permutationData.TreeWindUpperBendRange = sensitivities.upperBendRange;
	permutationData.TreeWindMaximumDisplacementPercent = sensitivities.maximumDisplacementPercent;
	permutationData.TreeWindTrunkGustInfluence = sensitivities.trunkGustInfluence;
	permutationData.TreeLeafGustInfluence = sensitivities.leafGustInfluence;
	permutationData.TreeTransientWindInfluence = sensitivities.transientWindInfluence;
	permutationData.TreeLeafTransientWindInfluence = sensitivities.leafTransientWindInfluence;
	permutationData.TreeLeafTransientFlutterMaximum = sensitivities.leafTransientFlutterMaximum;
	permutationData.TreeTransientMaximumBendMultiplier = sensitivities.transientMaximumBendMultiplier;
	if (sensitivities.hasBounds) {
		permutationData.TreeWindBoundsBase = sensitivities.boundMinimumZ;
		permutationData.TreeWindBoundsHeight = sensitivities.boundHeight;
		permutationData.TreeWindProbeBase = float4(sensitivities.probeBase.x, sensitivities.probeBase.y, sensitivities.probeBase.z, 0.0f);
		permutationData.TreeWindProbeTop = float4(sensitivities.probeTop.x, sensitivities.probeTop.y, sensitivities.probeTop.z, 0.0f);
	} else {
		permutationData.TreeWindBoundsBase = 0.0f;
		permutationData.TreeWindBoundsHeight = 0.0f;
		permutationData.TreeWindProbeBase = float4();
		permutationData.TreeWindProbeTop = float4();
	}
	UpdateTreeWindSpring();

	state->UpdatePermutationBuffer();
	state->BindVertexPermutationData(a_pass->shader);

	return [state, previous]() {
		state->permutationData.ExtraShaderDescriptor = previous.ExtraShaderDescriptor;
		state->permutationData.TreeBendModelSensitivity = previous.TreeBendModelSensitivity;
		state->permutationData.TreeLeafModelSensitivity = previous.TreeLeafModelSensitivity;
		state->permutationData.TreeWindUpperBendRange = previous.TreeWindUpperBendRange;
		state->permutationData.TreeWindMaximumDisplacementPercent = previous.TreeWindMaximumDisplacementPercent;
		state->permutationData.TreeWindBoundsBase = previous.TreeWindBoundsBase;
		state->permutationData.TreeWindBoundsHeight = previous.TreeWindBoundsHeight;
		state->permutationData.TreeWindProbeBase = previous.TreeWindProbeBase;
		state->permutationData.TreeWindProbeTop = previous.TreeWindProbeTop;
		state->permutationData.TreeWindTrunkGustInfluence = previous.TreeWindTrunkGustInfluence;
		state->permutationData.TreeLeafGustInfluence = previous.TreeLeafGustInfluence;
		state->permutationData.TreeTransientWindInfluence = previous.TreeTransientWindInfluence;
		state->permutationData.TreeLeafTransientWindInfluence = previous.TreeLeafTransientWindInfluence;
		state->permutationData.TreeLeafTransientFlutterMaximum = previous.TreeLeafTransientFlutterMaximum;
		state->permutationData.TreeTransientMaximumBendMultiplier = previous.TreeTransientMaximumBendMultiplier;
		state->UpdatePermutationBuffer();
	};
}

Wind::PerFrameData Wind::GetCommonBufferData() const
{
	return {
		runtimeState.visualizeWindField ? 1u : 0u,
		static_cast<uint32_t>(runtimeState.windFieldDebugView),
		{}
	};
}

void Wind::PostPostLoad()
{
	TreeWindPatcher::LoadAndInstall();
}

void Wind::DataLoaded()
{
	for (auto& effect : windEffects)
		effect->DataLoaded();
}

void Wind::UpdateWindEffects(float a_frameTime)
{
	for (auto& effect : windEffects)
		effect->Update(a_frameTime);
}

void Wind::OnSceneTransitionReset(bool)
{
	snapWindStorminess = true;
	for (auto& effect : windEffects)
		effect->Reset();
}
