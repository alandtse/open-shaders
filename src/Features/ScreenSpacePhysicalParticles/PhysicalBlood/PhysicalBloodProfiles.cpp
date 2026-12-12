#include "PhysicalBlood.h"

#include "Features/ScreenSpacePhysicalParticles/NifPath.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace
{
	namespace NifPath = ScreenSpacePhysicalParticles::NifPath;

	constexpr auto kDefaultBloodMeshProfiles = std::to_array<std::string_view>({ "bloodsprayimpact01.nif",
		"bloodspraylargearrow01.nif", "bloodspraylargeimpact01.nif",
		"bloodspraylargemist01.nif", "bloodsprayunarmedimpact01.nif",
		"bloodsprayarrowimpact01.nif", "bloodsprayhammerimpact01.nif" });

	constexpr std::string_view DistributionModeName(PhysicalBlood::DistributionMode a_mode)
	{
		switch (a_mode) {
		case PhysicalBlood::DistributionMode::kNormal:
			return "Normal";
		case PhysicalBlood::DistributionMode::kBiasLow:
			return "BiasLow";
		case PhysicalBlood::DistributionMode::kBiasHigh:
			return "BiasHigh";
		default:
			return "Uniform";
		}
	}

	bool TryParseDistributionMode(const json& a_value, PhysicalBlood::DistributionMode& a_result)
	{
		if (!a_value.is_string())
			return false;
		const auto name = a_value.get<std::string>();
		if (name == "Uniform")
			a_result = PhysicalBlood::DistributionMode::kUniform;
		else if (name == "Normal")
			a_result = PhysicalBlood::DistributionMode::kNormal;
		else if (name == "BiasLow")
			a_result = PhysicalBlood::DistributionMode::kBiasLow;
		else if (name == "BiasHigh")
			a_result = PhysicalBlood::DistributionMode::kBiasHigh;
		else
			return false;
		return true;
	}

	bool TryReadNumber(const json& a_value, float& a_result)
	{
		if (!a_value.is_number())
			return false;
		const auto raw = a_value.get<double>();
		if (!std::isfinite(raw) || raw < std::numeric_limits<float>::lowest() ||
			raw > std::numeric_limits<float>::max()) {
			return false;
		}
		a_result = static_cast<float>(raw);
		return true;
	}

	float ReadNumber(const json& a_object, std::string_view a_name, float a_fallback)
	{
		const auto value = a_object.find(a_name);
		float result{};
		return value != a_object.end() && TryReadNumber(*value, result) ? result : a_fallback;
	}

	int ReadInteger(
		const json& a_object,
		std::string_view a_name,
		int a_fallback,
		int a_minimum,
		int a_maximum)
	{
		const auto value = a_object.find(a_name);
		if (value == a_object.end() || !value->is_number())
			return a_fallback;
		const auto raw = value->get<double>();
		return std::isfinite(raw) ?
		           static_cast<int>(std::lround(std::clamp(
					   raw,
					   static_cast<double>(a_minimum),
					   static_cast<double>(a_maximum)))) :
		           a_fallback;
	}

	PhysicalBlood::DistributionRange ReadDistributionRange(
		const json& a_object,
		std::string_view a_name,
		const PhysicalBlood::DistributionRange& a_fallback,
		float a_lowerBound,
		float a_upperBound)
	{
		auto result = a_fallback;
		const auto value = a_object.find(a_name);
		if (value != a_object.end() && value->is_object()) {
			const auto minimum = value->find("Min");
			const auto maximum = value->find("Max");
			const auto distribution = value->find("Distribution");
			PhysicalBlood::DistributionRange parsed{};
			if (minimum != value->end() && maximum != value->end() &&
				distribution != value->end() && TryReadNumber(*minimum, parsed.minimum) &&
				TryReadNumber(*maximum, parsed.maximum) &&
				TryParseDistributionMode(*distribution, parsed.distribution)) {
				result = parsed;
			}
		}
		result.minimum = std::clamp(result.minimum, a_lowerBound, a_upperBound);
		result.maximum = std::clamp(result.maximum, a_lowerBound, a_upperBound);
		if (result.minimum > result.maximum)
			std::swap(result.minimum, result.maximum);
		return result;
	}

	void WriteDistributionRange(
		json& a_object,
		std::string_view a_name,
		PhysicalBlood::DistributionRange a_range,
		float a_lowerBound,
		float a_upperBound)
	{
		a_range.minimum = std::isfinite(a_range.minimum) ?
		                      std::clamp(a_range.minimum, a_lowerBound, a_upperBound) :
		                      a_lowerBound;
		a_range.maximum = std::isfinite(a_range.maximum) ?
		                      std::clamp(a_range.maximum, a_lowerBound, a_upperBound) :
		                      a_range.minimum;
		if (a_range.minimum > a_range.maximum)
			std::swap(a_range.minimum, a_range.maximum);
		a_object[a_name] = {
			{ "Min", a_range.minimum },
			{ "Max", a_range.maximum },
			{ "Distribution", DistributionModeName(a_range.distribution) }
		};
	}
}

void PhysicalBlood::PublishHookSettings()
{
	hookFeatureEnabled.store(settings.enabled, std::memory_order_release);
	hookNifHijackingEnabled.store(settings.hijackBloodMeshes, std::memory_order_release);
	hookSuppressBodyDecals.store(settings.suppressBodyDecals);
	hookSuppressMeshDecals.store(settings.suppressMeshDecals);
	hookReverseSprayFraction.store(settings.reverseSprayFraction);
	hookOpacity.store(settings.opacity, std::memory_order_release);
	hookWaterDeathEnabled.store(settings.waterDeathEnabled, std::memory_order_release);
	RefreshWeaponTrailActivationGate();
}

void PhysicalBlood::RestoreDefaultSettings()
{
	settings = {};
	maximumSplatsDraft = settings.maximumSplats;
	PublishHookSettings();
	ResetBloodMeshProfiles(settings.defaultEmission);
	pendingBloodMeshPath.clear();
	bloodMeshProfileMessage.clear();
	addingBloodMeshProfile = false;
	selectedEmissionDistributionIndex = 0;
	selectedTrailEmissionDistributionIndex = 0;
}

void PhysicalBlood::ResetBloodMeshProfiles(const EmissionSettings& a_emission)
{
	BloodMeshProfileList profiles;
	profiles.reserve(kDefaultBloodMeshProfiles.size());
	for (const auto& definition : kDefaultBloodMeshProfiles) {
		BloodMeshProfile profile{};
		profile.modelPath = std::string(definition);
		profile.matchMode = NifMatchMode::kFilename;
		profile.emission = a_emission;
		profiles.push_back(std::move(profile));
	}
	selectedBloodMeshProfileIndex = 0;
	PublishBloodMeshProfiles(std::move(profiles));
}

std::shared_ptr<const PhysicalBlood::BloodMeshProfileList>
PhysicalBlood::LoadBloodMeshProfiles() const noexcept
{
	return bloodMeshProfiles.load(std::memory_order_acquire);
}

void PhysicalBlood::PublishBloodMeshProfiles(BloodMeshProfileList a_profiles)
{
	bloodMeshProfiles.store(
		std::make_shared<const BloodMeshProfileList>(std::move(a_profiles)),
		std::memory_order_release);
}

bool PhysicalBlood::IsValidNifPath(std::string_view a_normalizedPath)
{
	return NifPath::IsValid(a_normalizedPath);
}

PhysicalBlood::EmissionSettings PhysicalBlood::LoadEmissionSettings(
	const json& a_json,
	const EmissionSettings& a_defaults)
{
	EmissionSettings emission = a_defaults;
	emission.particlesPerHit = ReadInteger(
		a_json, "ParticlesPerHit", emission.particlesPerHit, 0, 256);
	emission.ribbonsPerHit = ReadInteger(a_json, "RibbonsPerHit", emission.ribbonsPerHit, 0, 32);
	emission.initialSpeed = ReadDistributionRange(
		a_json, "InitialSpeed", emission.initialSpeed, 0.0F, 2500.0F);
	emission.horizontalAngleDegrees = ReadDistributionRange(
		a_json,
		"HorizontalAngleDegrees",
		emission.horizontalAngleDegrees,
		-45.0F,
		45.0F);
	emission.verticalAngleDegrees = ReadDistributionRange(
		a_json,
		"VerticalAngleDegrees",
		emission.verticalAngleDegrees,
		-45.0F,
		45.0F);
	emission.particleLifetime = ReadDistributionRange(
		a_json, "ParticleLifetime", emission.particleLifetime, 0.10F, 6.0F);
	emission.particleSize = ReadDistributionRange(
		a_json, "ParticleSize", emission.particleSize, 0.0F, 20.0F);
	return emission;
}

void PhysicalBlood::SaveEmissionSettings(json& a_json, const EmissionSettings& a_emission)
{
	a_json["ParticlesPerHit"] = a_emission.particlesPerHit;
	a_json["RibbonsPerHit"] = a_emission.ribbonsPerHit;
	WriteDistributionRange(a_json, "InitialSpeed", a_emission.initialSpeed, 0.0F, 2500.0F);
	WriteDistributionRange(
		a_json, "HorizontalAngleDegrees", a_emission.horizontalAngleDegrees, -45.0F, 45.0F);
	WriteDistributionRange(
		a_json, "VerticalAngleDegrees", a_emission.verticalAngleDegrees, -45.0F, 45.0F);
	WriteDistributionRange(
		a_json, "ParticleLifetime", a_emission.particleLifetime, 0.10F, 6.0F);
	WriteDistributionRange(a_json, "ParticleSize", a_emission.particleSize, 0.0F, 20.0F);
}

void PhysicalBlood::LoadSettings(json& a_json)
{
	const bool wasEnabled = hookFeatureEnabled.load(std::memory_order_acquire);
	settings.enabled = a_json.value("Enabled", settings.enabled);
	settings.suppressBodyDecals = a_json.value("SuppressBodyDecals", a_json.value("SuppressBloodDecals", settings.suppressBodyDecals));
	settings.suppressMeshDecals = a_json.value("SuppressMeshDecals", a_json.value("SuppressBloodDecals", settings.suppressMeshDecals));
	settings.reverseSprayFraction = std::clamp(ReadNumber(a_json, "ReverseSprayFraction", settings.reverseSprayFraction), 0.0F, 1.0F);
	settings.maximumParticles = std::min(a_json.value("MaximumParticles", settings.maximumParticles),
		ScreenSpacePhysicalParticles::Core::ParticleRuntime::kMaximumCapacity);
	settings.defaultEmission = LoadEmissionSettings(a_json, settings.defaultEmission);
	settings.ribbonLifetime = ReadDistributionRange(a_json, "RibbonLifetime", settings.ribbonLifetime, .1F, 6.0F);
	settings.ribbonBreakTime = std::clamp(ReadNumber(a_json, "RibbonBreakTime", settings.ribbonBreakTime), .02F, 3.0F);
	settings.weaponTrailRibbonsPerUnit = std::clamp(ReadNumber(a_json, "WeaponTrailRibbonsPerUnit", settings.weaponTrailRibbonsPerUnit), 0.0F, .25F);
	settings.gravity = std::clamp(a_json.value("Gravity", settings.gravity), 200.0F, 1800.0F);
	settings.drag = std::clamp(a_json.value("Drag", settings.drag), 0.0F, 2.5F);
	settings.velocityStretch = std::clamp(a_json.value("VelocityStretch", settings.velocityStretch), 1.0F, 12.0F);
	settings.actorCoatingLifetime = std::clamp(a_json.value("ActorCoatingLifetime", settings.actorCoatingLifetime), 0.0F, 3600.0F);
	settings.splatLifetime = std::clamp(a_json.value("SplatLifetime", settings.splatLifetime), 1.0F, 60.0F);
	settings.rainWashMultiplier = std::clamp(ReadNumber(a_json, "RainWashMultiplier", settings.rainWashMultiplier), 1.0F, 20.0F);
	settings.opacity = std::clamp(a_json.value("Opacity", settings.opacity), 0.1F, 1.0F);
	settings.maximumSplats = std::clamp(
		a_json.value("MaximumSplats", settings.maximumSplats),
		kMinimumOwnedSplatCapacity,
		kMaximumOwnedSplatCapacity);
	maximumSplatsDraft = settings.maximumSplats;
	settings.waterUpdateRate = std::clamp(a_json.value("WaterUpdateRate", settings.waterUpdateRate), 20.0F, 120.0F);
	settings.waterFlowSpeed = std::clamp(a_json.value("WaterFlowSpeed", settings.waterFlowSpeed), 0.0F, 600.0F);
	settings.waterDiffusion = std::clamp(a_json.value("WaterDiffusion", settings.waterDiffusion), 0.0F, 1.0F);
	settings.waterDissipation = std::clamp(a_json.value("WaterDissipation", settings.waterDissipation), 0.0F, 1.0F);
	settings.waterImpactSizeMultiplier =
		std::clamp(a_json.value("WaterImpactSizeMultiplier", settings.waterImpactSizeMultiplier), 0.5F, 5.0F);
	settings.waterImpactStrength =
		std::clamp(a_json.value("WaterImpactStrength", settings.waterImpactStrength), 0.10F, 3.00F);
	settings.waterOpacity =
		std::clamp(a_json.value("WaterOpacity", settings.waterOpacity), 0.0F, 1.0F);
	settings.waterMixingTime =
		std::clamp(a_json.value("WaterMixingTime", settings.waterMixingTime), 0.05F, 2.0F);

	auto profilesSnapshot = LoadBloodMeshProfiles();
	BloodMeshProfileList profiles = profilesSnapshot ? *profilesSnapshot : BloodMeshProfileList{};
	const auto readBool = [](const json& a_object, std::string_view a_name, bool a_fallback) {
		const auto value = a_object.find(a_name);
		return value != a_object.end() && value->is_boolean() ? value->get<bool>() : a_fallback;
	};
	if (const auto death = a_json.find("WaterDeathBlood"); death != a_json.end() && death->is_object()) {
		settings.waterDeathEnabled = readBool(*death, "Enabled", settings.waterDeathEnabled);
		settings.waterDeathDuration = std::clamp(ReadNumber(*death, "Duration", settings.waterDeathDuration), 0.5F, 60.0F);
		settings.waterDeathRate = std::clamp(ReadNumber(*death, "PigmentPerSecond", settings.waterDeathRate), 0.0F, 100.0F);
		settings.waterDeathSpread = std::clamp(ReadNumber(*death, "StainRadius", settings.waterDeathSpread), 0.1F, 100.0F);
	}
	if (auto trail = a_json.find("WeaponTrail");
		trail != a_json.end() && trail->is_object()) {
		settings.weaponTrailsEnabled = readBool(
			*trail, "Enabled", settings.weaponTrailsEnabled);
		settings.weaponTrailDropletsPerUnit = std::clamp(
			ReadNumber(*trail, "DropletsPerUnit", settings.weaponTrailDropletsPerUnit),
			0.0F,
			5.0F);
		settings.weaponTrailParticleLifetime = ReadDistributionRange(
			*trail,
			"ParticleLifetime",
			settings.weaponTrailParticleLifetime,
			0.10F,
			6.0F);
		settings.weaponTrailParticleSize = ReadDistributionRange(
			*trail,
			"ParticleSize",
			settings.weaponTrailParticleSize,
			0.0F,
			20.0F);
		settings.weaponTrailLength = std::clamp(
			ReadNumber(*trail, "Length", settings.weaponTrailLength), 0.0F, 180.0F);
		settings.weaponTrailDuration = std::clamp(
			ReadNumber(*trail, "Duration", settings.weaponTrailDuration), 0.10F, 1.50F);
		settings.weaponTrailVelocityInheritance = std::clamp(
			ReadNumber(
				*trail,
				"VelocityInheritance",
				settings.weaponTrailVelocityInheritance),
			0.0F,
			0.3F);
		settings.weaponTrailBladeBias = std::clamp(
			ReadNumber(*trail, "BladeBias", settings.weaponTrailBladeBias), -1.0F, 1.0F);
	}
	if (wasEnabled && !settings.enabled)
		runtimeResetPending.store(true, std::memory_order_release);

	if (auto hijack = a_json.find("HijackBloodMesh"); hijack != a_json.end() && hijack->is_object()) {
		settings.hijackBloodMeshes = readBool(*hijack, "Enabled", settings.hijackBloodMeshes);
		if (auto profileEntries = hijack->find("Profiles");
			profileEntries != hijack->end() && profileEntries->is_object()) {
			profiles.clear();
			for (const auto& [rawPath, profileJson] : profileEntries->items()) {
				if (!profileJson.is_object()) {
					logger::warn("[Physical Blood] Ignored non-object blood mesh profile '{}'", rawPath);
					continue;
				}

				auto normalized = NifPath::Normalize(rawPath);
				const auto matchMode = normalized.contains('\\') ? NifMatchMode::kExactPath : NifMatchMode::kFilename;
				if (matchMode == NifMatchMode::kFilename)
					normalized = std::string(NifPath::Filename(normalized));
				if (!IsValidNifPath(normalized)) {
					logger::warn("[Physical Blood] Ignored invalid blood mesh profile path '{}'", rawPath);
					continue;
				}

				auto existing = std::ranges::find_if(profiles, [&](const auto& a_profile) {
					return a_profile.matchMode == matchMode && a_profile.modelPath == normalized;
				});
				if (existing == profiles.end()) {
					if (profiles.size() >= kMaxBloodMeshProfiles) {
						logger::warn(
							"[Physical Blood] Ignored blood mesh profile '{}': limit is {}",
							rawPath,
							kMaxBloodMeshProfiles);
						continue;
					}
					BloodMeshProfile custom{};
					custom.modelPath = std::move(normalized);
					custom.matchMode = matchMode;
					custom.emission = settings.defaultEmission;
					profiles.push_back(std::move(custom));
					existing = std::prev(profiles.end());
				}

				existing->enabled = readBool(profileJson, "Enabled", existing->enabled);
				existing->suppressOriginal =
					readBool(profileJson, "DoNotSpawnOriginalMesh", existing->suppressOriginal);
				existing->emission = LoadEmissionSettings(profileJson, existing->emission);
			}
		}
	}
	selectedBloodMeshProfileIndex = profiles.empty() ?
	                                    0 :
	                                    std::min(selectedBloodMeshProfileIndex, profiles.size() - 1);
	PublishBloodMeshProfiles(std::move(profiles));
	PublishHookSettings();
}

void PhysicalBlood::SaveSettings(json& a_json)
{
	a_json = {
		{ "Enabled", settings.enabled },
		{ "RibbonBreakTime", settings.ribbonBreakTime },
		{ "WeaponTrailRibbonsPerUnit", settings.weaponTrailRibbonsPerUnit },
		{ "SuppressBodyDecals", settings.suppressBodyDecals },
		{ "SuppressMeshDecals", settings.suppressMeshDecals },
		{ "ReverseSprayFraction", settings.reverseSprayFraction },
		{ "Gravity", settings.gravity },
		{ "Drag", settings.drag },
		{ "VelocityStretch", settings.velocityStretch },
		{ "SplatLifetime", settings.splatLifetime },
		{ "ActorCoatingLifetime", settings.actorCoatingLifetime },
		{ "RainWashMultiplier", settings.rainWashMultiplier },
		{ "Opacity", settings.opacity },
		{ "MaximumSplats", settings.maximumSplats },
		{ "MaximumParticles", settings.maximumParticles },
		{ "WaterUpdateRate", settings.waterUpdateRate },
		{ "WaterFlowSpeed", settings.waterFlowSpeed },
		{ "WaterDiffusion", settings.waterDiffusion },
		{ "WaterDissipation", settings.waterDissipation },
		{ "WaterImpactSizeMultiplier", settings.waterImpactSizeMultiplier },
		{ "WaterImpactStrength", settings.waterImpactStrength },
		{ "WaterOpacity", settings.waterOpacity },
		{ "WaterMixingTime", settings.waterMixingTime }
	};
	SaveEmissionSettings(a_json, settings.defaultEmission);
	WriteDistributionRange(a_json, "RibbonLifetime", settings.ribbonLifetime, .1F, 6.0F);
	a_json["WaterDeathBlood"] = {
		{ "Enabled", settings.waterDeathEnabled },
		{ "Duration", settings.waterDeathDuration },
		{ "PigmentPerSecond", settings.waterDeathRate },
		{ "StainRadius", settings.waterDeathSpread }
	};
	json profileJson = json::object();
	const auto profiles = LoadBloodMeshProfiles();
	const bool hijackingEnabled = settings.hijackBloodMeshes;
	if (profiles) {
		for (const auto& profile : *profiles) {
			json entry{
				{ "Enabled", profile.enabled },
				{ "DoNotSpawnOriginalMesh", profile.suppressOriginal }
			};
			SaveEmissionSettings(entry, profile.emission);
			profileJson[profile.modelPath] = std::move(entry);
		}
	}
	a_json["HijackBloodMesh"] = {
		{ "Enabled", hijackingEnabled },
		{ "Profiles", std::move(profileJson) }
	};
	json weaponTrail{
		{ "Enabled", settings.weaponTrailsEnabled },
		{ "DropletsPerUnit", settings.weaponTrailDropletsPerUnit },
		{ "Length", settings.weaponTrailLength },
		{ "Duration", settings.weaponTrailDuration },
		{ "VelocityInheritance", settings.weaponTrailVelocityInheritance },
		{ "BladeBias", settings.weaponTrailBladeBias }
	};
	WriteDistributionRange(
		weaponTrail,
		"ParticleLifetime",
		settings.weaponTrailParticleLifetime,
		0.10F,
		6.0F);
	WriteDistributionRange(
		weaponTrail,
		"ParticleSize",
		settings.weaponTrailParticleSize,
		0.0F,
		20.0F);
	a_json["WeaponTrail"] = std::move(weaponTrail);
}
