#include "ProjectileMagicWindRouter.h"

#include "Features/Wind/TransientWindImpulse.h"
#include "Features/Wind/Wind.h"
#include "Features/Wind/WindEffects/ImpactDeduplication.h"
#include "Features/Wind/WindMath.h"
#include "FlightWake.h"
#include "FusRoDahWind.h"
#include "I18n/I18n.h"
#include "ProjectileHookDispatcher.h"
#include "ProjectileObservations.h"
#include "SpellShoutWindRouter.h"
#include "StormCallRecords.h"
#include "Utils/ActorUtils.h"
#include "Utils/Logging.h"
#include "Utils/UI.h"
#include "WeaponThrowVRWind.h"

#include <algorithm>
#include <cmath>
#include <nlohmann/json.hpp>
#include <numbers>

namespace
{
	constexpr float kMinimumStrength = 0.0f;
	constexpr float kMaximumStrength = 5.0f;
	constexpr float kMinimumRadiusMultiplier = 0.25f;
	constexpr float kMaximumRadiusMultiplier = 3.0f;
	constexpr float kMinimumRadius = 96.0f;
	constexpr float kMaximumRadius = 2400.0f;
	constexpr float kMinimumRange = 400.0f;
	constexpr float kMaximumRange = 6000.0f;
	constexpr float kDuplicateWindow = 0.25f;
	constexpr float kCrossImpactWindow = 0.04f;
	constexpr float kBurstWindow = 0.1f;
	constexpr std::size_t kMaximumSourcesPerBurst = 16;
	constexpr std::size_t kMaximumRecentImpacts = 96;
	constexpr std::size_t kMaximumPendingCasts = 96;
	constexpr float kPhysicalProjectileStrength = 0.35f;
	constexpr float kMinimumFlightWakeSpeed = 400.0f;
	constexpr float kFullStrengthFlightWakeSpeed = 2500.0f;
	constexpr float kFlightWakeRadiusScale = 0.5f;
	constexpr float kFlightWakeMinimumRadius = 48.0f;
	constexpr float kFlightWakeMaximumRadius = 400.0f;
	constexpr float kFlightWakeBowLengthScale = 1.5f;
	constexpr float kFlightWakeLengthScale = 4.0f;

}

using WindMath::GetHorizontalVelocityDirection;

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	ProjectileMagicWindRouter::Settings,
	enabled,
	physicalProjectiles,
	flightWakes,
	launchStrength,
	impactStrength,
	flightWakeStrength,
	dragonStrength,
	radiusMultiplier,
	decayTime)

ProjectileMagicWindRouter::ProjectileMagicWindRouter()
{
	PublishHookSettings();
	ProjectileHookDispatcher::GetSingleton().AddImpactObserver(
		this, ProjectileHookDispatcher::ImpactObserverTrampoline<ProjectileMagicWindRouter, &ProjectileMagicWindRouter::ObserveImpact>);
}

ProjectileMagicWindRouter::~ProjectileMagicWindRouter()
{
	ProjectileHookDispatcher::GetSingleton().RemoveObservers(this);
}

std::string ProjectileMagicWindRouter::GetDisplayName() const
{
	return T("feature.wind.wind_effect.projectile_magic.name", "Projectile Magic");
}

void ProjectileMagicWindRouter::DrawSettings()
{
	if (ImGui::Checkbox(T("feature.wind.wind_effect.projectile_magic.enabled", "Enable Projectile Wind"),
			&settings.enabled) &&
		!settings.enabled) {
		Reset();
	}
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T("feature.wind.wind_effect.projectile_magic.enabled_tooltip",
			"Automatically adds launch and impact wind to loaded projectile spells, including mod-added magic."));

	ImGui::BeginDisabled(!settings.enabled);
	bool observationChanged = ImGui::Checkbox(
		T("feature.wind.wind_effect.projectile_magic.physical_projectiles", "Physical Projectiles"),
		&settings.physicalProjectiles);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T("feature.wind.wind_effect.projectile_magic.physical_projectiles_tooltip",
			"Adds weak impact and flight wind to arrows, bolts, and other projectiles without a spell or magic effect."));
	if (ImGui::Checkbox(T("feature.wind.wind_effect.projectile_magic.flight_wakes", "Flight Wakes"),
			&settings.flightWakes)) {
		observationChanged = true;
		if (!settings.flightWakes)
			globals::features::wind.SetAttachedTransientWindSources(
				Wind::TransientWindSourceOwner::ProjectileFlight, {});
	}
	if (observationChanged && recordsLoaded)
		RegisterProjectileObservation();
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T("feature.wind.wind_effect.projectile_magic.flight_wakes_tooltip",
			"Adds air disturbance around projectiles while they fly."));
	ImGui::BeginDisabled(!settings.flightWakes);
	ImGui::SliderFloat(T("feature.wind.wind_effect.projectile_magic.flight_wake_strength", "Flight Wake Strength"),
		&settings.flightWakeStrength, kMinimumStrength, kMaximumStrength, "%.2fx", ImGuiSliderFlags_AlwaysClamp);
	ImGui::EndDisabled();
	ImGui::SliderFloat(T("feature.wind.wind_effect.projectile_magic.launch", "Launch Strength"),
		&settings.launchStrength, kMinimumStrength, kMaximumStrength, "%.2fx", ImGuiSliderFlags_AlwaysClamp);
	ImGui::SliderFloat(T("feature.wind.wind_effect.projectile_magic.impact", "Impact Strength"),
		&settings.impactStrength, kMinimumStrength, kMaximumStrength, "%.2fx", ImGuiSliderFlags_AlwaysClamp);
	ImGui::SliderFloat(T("feature.wind.wind_effect.projectile_magic.dragon", "Dragon Strength"),
		&settings.dragonStrength, kMinimumStrength, kMaximumStrength, "%.2fx", ImGuiSliderFlags_AlwaysClamp);
	ImGui::SliderFloat(T("feature.wind.wind_effect.projectile_magic.radius", "Impact Radius"),
		&settings.radiusMultiplier, kMinimumRadiusMultiplier, kMaximumRadiusMultiplier, "%.2fx",
		ImGuiSliderFlags_AlwaysClamp);
	ImGui::SliderFloat(T("feature.wind.wind_effect.projectile_magic.decay", "Trailing Falloff"),
		&settings.decayTime, 0.0f, WindField::kTransientImpulseMaximumDecayTime, "%.2f s",
		ImGuiSliderFlags_AlwaysClamp);
	ImGui::EndDisabled();
	PublishHookSettings();
}

void ProjectileMagicWindRouter::LoadSettings(const nlohmann::json& a_json)
{
	settings = a_json;
	SanitizeSettings();
	PublishHookSettings();
	if (recordsLoaded)
		RegisterProjectileObservation();
}

void ProjectileMagicWindRouter::SaveSettings(nlohmann::json& a_json) const
{
	a_json = settings;
}

void ProjectileMagicWindRouter::RestoreDefaultSettings()
{
	settings = {};
	PublishHookSettings();
}

void ProjectileMagicWindRouter::DataLoaded()
{
	if (recordsLoaded)
		return;
	auto* dataHandler = RE::TESDataHandler::GetSingleton();
	auto* eventSourceHolder = RE::ScriptEventSourceHolder::GetSingleton();
	if (!dataHandler || !eventSourceHolder) {
		logger::warn("Unable to register projectile magic wind: game data is unavailable");
		return;
	}

	projectileProfiles.clear();
	magicEffectProfiles.clear();
	magicItemProfiles.clear();
	excludedMagicItems.clear();
	excludedMagicEffects.clear();
	shoutMagicItems.clear();
	for (const auto* shout : dataHandler->GetFormArray<RE::TESShout>()) {
		if (!shout)
			continue;
		for (const auto& variation : shout->variations) {
			if (variation.spell)
				shoutMagicItems.emplace(variation.spell->GetFormID());
		}
	}
	for (const auto& bolt : StormCallRecords::kBolts) {
		if (const auto* spell = StormCallRecords::ResolveBolt(*dataHandler, bolt))
			excludedMagicItems.emplace(spell->GetFormID());
	}
	SpellShoutWindRouter::CollectOwnedMagicItems(*dataHandler, excludedMagicItems);
	FusRoDahWind::CollectOwnedMagicItems(*dataHandler, excludedMagicItems);
	for (const auto formID : excludedMagicItems) {
		const auto* form = RE::TESForm::LookupByID(formID);
		const auto* magicItem = form ? form->As<RE::MagicItem>() : nullptr;
		if (!magicItem)
			continue;
		for (const auto* effect : magicItem->effects) {
			if (effect && effect->baseEffect)
				excludedMagicEffects.emplace(effect->baseEffect->GetFormID());
		}
	}
	for (const auto* effect : dataHandler->GetFormArray<RE::EffectSetting>()) {
		if (!effect)
			continue;
		if (const auto profile = ClassifyMagicEffect(effect)) {
			magicEffectProfiles.emplace(effect->GetFormID(), *profile);
			if (effect->data.projectileBase) {
				projectileProfiles.insert_or_assign(effect->data.projectileBase->GetFormID(), *profile);
				ProjectileHookDispatcher::GetSingleton().ObserveProjectileType(
					*effect->data.projectileBase, ProjectileHookDispatcher::Event::Impact);
			}
		}
	}

	const auto indexMagicItems = [&](const auto& a_items) {
		for (const auto* item : a_items) {
			if (const auto profile = ClassifyMagicItem(item))
				magicItemProfiles.emplace(item->GetFormID(), *profile);
		}
	};
	indexMagicItems(dataHandler->GetFormArray<RE::SpellItem>());
	indexMagicItems(dataHandler->GetFormArray<RE::ScrollItem>());
	indexMagicItems(dataHandler->GetFormArray<RE::EnchantmentItem>());

	RegisterProjectileObservation();

	eventSourceHolder->AddEventSink<RE::TESSpellCastEvent>(this);
	recordsLoaded = true;
	logger::debug("Registered projectile magic wind: {} magic items, {} effects, and {} projectiles",
		magicItemProfiles.size(), magicEffectProfiles.size(), projectileProfiles.size());
}

RE::BSEventNotifyControl ProjectileMagicWindRouter::ProcessEvent(const RE::TESSpellCastEvent* a_event,
	RE::BSTEventSource<RE::TESSpellCastEvent>*)
{
	if (!a_event || !a_event->object || excludedMagicItems.contains(a_event->spell) ||
		!magicItemProfiles.contains(a_event->spell))
		return RE::BSEventNotifyControl::kContinue;
	auto* actor = a_event->object->As<RE::Actor>();
	if (!actor)
		return RE::BSEventNotifyControl::kContinue;

	const PendingCast cast{ actor->GetHandle(), actor->GetFormID(), a_event->spell };
	std::lock_guard lock(pendingMutex);
	const auto duplicate = std::ranges::find_if(pendingCasts, [&](const PendingCast& a_pending) {
		return a_pending.actorFormID == cast.actorFormID && a_pending.spellFormID == cast.spellFormID;
	});
	if (duplicate == pendingCasts.end()) {
		if (pendingCasts.size() >= kMaximumPendingCasts)
			pendingCasts.erase(pendingCasts.begin());
		pendingCasts.push_back(cast);
	}
	return RE::BSEventNotifyControl::kContinue;
}

void ProjectileMagicWindRouter::Update(float)
{
	std::vector<PendingImpact> impacts;
	std::vector<PendingCast> casts;
	std::unordered_map<std::uintptr_t, PendingFlight> flights;
	bool limitReached = false;
	{
		std::lock_guard lock(pendingMutex);
		impacts.swap(pendingImpacts);
		casts.swap(pendingCasts);
		flights.swap(pendingFlights);
		std::swap(limitReached, pendingLimitReached);
	}
	if (!settings.enabled) {
		activeFlightWakes.store(0, std::memory_order_relaxed);
		globals::features::wind.SetAttachedTransientWindSources(
			Wind::TransientWindSourceOwner::ProjectileFlight, {});
		return;
	}

	std::vector<Wind::TransientWindSourceSubmission> attachedSources;
	if (settings.flightWakes && settings.flightWakeStrength > 0.0f) {
		static Util::OnceFlag limitReported;
		if (limitReached && limitReported.First())
			logger::warn("[Wind] More than {} projectiles in flight at once; the extra ones leave no wake", WindEffects::kMaximumPendingProjectiles);

		attachedSources.reserve(flights.size());
		for (const auto& entry : flights) {
			const auto& flight = entry.second;
			const float radius = std::clamp(flight.profile.radius * kFlightWakeRadiusScale,
				kFlightWakeMinimumRadius, kFlightWakeMaximumRadius);
			const WindEffects::FlightWakeShape shape{
				radius, radius * kFlightWakeBowLengthScale, radius * kFlightWakeLengthScale
			};
			const auto wake = WindEffects::MakeFlightWake(
				{ flight.position.x, flight.position.y, flight.position.z },
				{ flight.velocity.x, flight.velocity.y, flight.velocity.z },
				kMinimumFlightWakeSpeed, kFullStrengthFlightWakeSpeed,
				settings.flightWakeStrength * flight.profile.strength, shape);
			if (wake) {
				attachedSources.push_back(*wake);
				lastFlightSpeed.store(flight.velocity.Length(), std::memory_order_relaxed);
			}
		}
	}
	globals::features::wind.SetAttachedTransientWindSources(
		Wind::TransientWindSourceOwner::ProjectileFlight, attachedSources);
	activeFlightWakes.store(static_cast<std::uint32_t>(attachedSources.size()), std::memory_order_relaxed);
	flightWakeSamples.fetch_add(attachedSources.size(), std::memory_order_relaxed);

	for (const auto& cast : casts)
		EmitCast(cast);
	for (const auto& impact : impacts)
		EmitImpact(impact);
}

void ProjectileMagicWindRouter::Reset()
{
	{
		std::lock_guard lock(pendingMutex);
		recentImpacts.clear();
		pendingImpacts.clear();
		pendingCasts.clear();
		pendingFlights.clear();
		pendingLimitReached = false;
	}
	activeFlightWakes.store(0, std::memory_order_relaxed);
	globals::features::wind.ClearTransientWindSources(Wind::TransientWindSourceOwner::ProjectileMagic);
	globals::features::wind.ClearTransientWindSources(Wind::TransientWindSourceOwner::ProjectileFlight);
}

void ProjectileMagicWindRouter::ObserveImpact(RE::Projectile& a_projectile,
	const RE::NiPoint3& a_position, const RE::NiPoint3& a_velocity)
{
	if (!std::isfinite(a_position.x) || !std::isfinite(a_position.y) || !std::isfinite(a_position.z))
		return;
	const auto& runtimeData = a_projectile.GetProjectileRuntimeData();
	if (!IsAffectedProjectile(a_projectile))
		return;
	const auto profile = FindRuntimeProfile(a_projectile);
	if (!profile || profile->explosive)
		return;

	std::lock_guard lock(pendingMutex);
	if (!AcceptImpactLocked(a_projectile, a_position))
		return;
	if (pendingImpacts.size() >= kMaximumRecentImpacts)
		pendingImpacts.erase(pendingImpacts.begin());
	pendingImpacts.push_back({ a_position, a_velocity, *profile, !runtimeData.spell && !runtimeData.avEffect });
}

void ProjectileMagicWindRouter::ObserveMotionCallback(void* a_owner, RE::Projectile& a_projectile, float)
{
	static_cast<ProjectileMagicWindRouter*>(a_owner)->ObserveMotion(a_projectile);
}

void ProjectileMagicWindRouter::ObserveMotion(RE::Projectile& a_projectile)
{
	// A lodged projectile keeps its launch velocity, so it would trail a wake forever.
	if (!enabledActive.load(std::memory_order_acquire) || !flightWakesActive.load(std::memory_order_acquire) ||
		!a_projectile.GetProjectileRuntimeData().impacts.empty() || !IsAffectedProjectile(a_projectile))
		return;
	const auto* base = a_projectile.GetProjectileBase();
	if (!base || WeaponThrowVRWind::IsOwnedProjectile(*base))
		return;
	const auto profile = FindRuntimeProfile(a_projectile);
	if (!profile)
		return;
	const auto position = a_projectile.GetPosition();
	const auto velocity = WindEffects::GetProjectileVelocity(a_projectile);
	if (!std::isfinite(position.x) || !std::isfinite(position.y) || !std::isfinite(position.z) ||
		!std::isfinite(velocity.x) || !std::isfinite(velocity.y) || !std::isfinite(velocity.z)) {
		return;
	}

	const auto identity = reinterpret_cast<std::uintptr_t>(std::addressof(a_projectile));
	std::lock_guard lock(pendingMutex);
	WindEffects::StoreObservation(pendingFlights, pendingLimitReached, identity, PendingFlight{ position, velocity, *profile });
}

bool ProjectileMagicWindRouter::IsAffectedProjectile(RE::Projectile& a_projectile) const
{
	const auto& runtimeData = a_projectile.GetProjectileRuntimeData();
	return physicalProjectilesActive.load(std::memory_order_acquire) || runtimeData.spell || runtimeData.avEffect;
}

void ProjectileMagicWindRouter::RegisterProjectileObservation()
{
	if (settings.physicalProjectiles) {
		if (auto* dataHandler = RE::TESDataHandler::GetSingleton())
			ObservePhysicalProjectiles(*dataHandler, ProjectileHookDispatcher::Event::Impact);
	}
	if (settings.flightWakes)
		RegisterFlightObservation();
}

void ProjectileMagicWindRouter::RegisterFlightObservation()
{
	auto& dispatcher = ProjectileHookDispatcher::GetSingleton();
	dispatcher.AddMotionObserver(this, ObserveMotionCallback);
	for (const auto& entry : projectileProfiles) {
		const auto* projectile = RE::TESForm::LookupByID<RE::BGSProjectile>(entry.first);
		if (projectile)
			dispatcher.ObserveProjectileType(*projectile, ProjectileHookDispatcher::Event::Motion);
	}
	if (auto* dataHandler = RE::TESDataHandler::GetSingleton())
		ObservePhysicalProjectiles(*dataHandler, ProjectileHookDispatcher::Event::Motion);
}

void ProjectileMagicWindRouter::ObservePhysicalProjectiles(
	RE::TESDataHandler& a_dataHandler, ProjectileHookDispatcher::Event a_event)
{
	for (const auto* projectile : a_dataHandler.GetFormArray<RE::BGSProjectile>()) {
		const auto profile = ClassifyProjectile(projectile);
		if (profile && (a_event == ProjectileHookDispatcher::Event::Motion || !profile->explosive))
			ProjectileHookDispatcher::GetSingleton().ObserveProjectileType(*projectile, a_event);
	}
}

std::optional<ProjectileMagicWindRouter::ProjectileProfile> ProjectileMagicWindRouter::ClassifyProjectile(
	const RE::BGSProjectile* a_projectile, float a_area)
{
	if (!a_projectile)
		return std::nullopt;
	const float range = Util::ClampFinite(a_projectile->data.range, kMinimumRange, kMaximumRange, 2000.0f);
	const float collisionRadius = Util::ClampFinite(
		a_projectile->data.collisionRadius * 4.0f, kMinimumRadius, kMaximumRadius, kMinimumRadius);
	const float radius = std::clamp(std::max(collisionRadius, a_area), kMinimumRadius, kMaximumRadius);
	const float force = std::isfinite(a_projectile->data.force) ? std::max(a_projectile->data.force, 0.0f) : 0.0f;
	const float strength = std::clamp(0.45f + radius / 1200.0f + std::sqrt(std::min(force, 5000.0f) / 5000.0f),
		0.5f, 2.5f);
	const float speed = Util::ClampFinite(a_projectile->data.speed, 400.0f, 5000.0f, 1800.0f);
	const float coneHalfAngle = std::clamp(10.0f + radius / std::max(range, 1.0f) * 180.0f, 10.0f, 40.0f);
	const bool explosive = a_projectile->data.explosionType ||
	                       a_projectile->data.flags.all(RE::BGSProjectileData::BGSProjectileFlags::kExplosion);
	return ProjectileProfile{
		range, radius, strength, speed,
		std::cos(coneHalfAngle * std::numbers::pi_v<float> / 180.0f), explosive, false, false,
		force > 0.0f || (a_projectile->data.explosionType &&
							std::isfinite(a_projectile->data.explosionType->data.force) &&
							a_projectile->data.explosionType->data.force > 0.0f)
	};
}

std::optional<ProjectileMagicWindRouter::ProjectileProfile> ProjectileMagicWindRouter::ClassifyMagicEffect(
	const RE::EffectSetting* a_effect, float a_area)
{
	if (!a_effect || !a_effect->data.projectileBase)
		return std::nullopt;
	auto profile = ClassifyProjectile(a_effect->data.projectileBase, a_area);
	if (profile && a_effect->data.explosion) {
		profile->explosive = true;
		profile->nativePhysics = profile->nativePhysics ||
		                         (std::isfinite(a_effect->data.explosion->data.force) &&
									 a_effect->data.explosion->data.force > 0.0f);
	}
	return profile;
}

std::optional<ProjectileMagicWindRouter::ProjectileProfile> ProjectileMagicWindRouter::ClassifyMagicItem(
	const RE::MagicItem* a_magicItem)
{
	if (!a_magicItem)
		return std::nullopt;
	std::optional<ProjectileProfile> result;
	for (const auto* effect : a_magicItem->effects) {
		if (!effect)
			continue;
		auto profile = ClassifyMagicEffect(effect->baseEffect, static_cast<float>(effect->effectItem.area));
		if (!profile)
			continue;
		const bool nativePhysics = (result && result->nativePhysics) || profile->nativePhysics;
		if (!result || profile->radius > result->radius)
			result = profile;
		result->nativePhysics = nativePhysics;
	}
	if (result) {
		result->range = std::clamp(std::max(result->range, a_magicItem->GetRange()), kMinimumRange, kMaximumRange);
		result->concentration = a_magicItem->GetCastingType() == RE::MagicSystem::CastingType::kConcentration;
		result->selfDelivery = a_magicItem->GetDelivery() == RE::MagicSystem::Delivery::kSelf;
	}
	return result;
}

std::optional<ProjectileMagicWindRouter::ProjectileProfile> ProjectileMagicWindRouter::FindRuntimeProfile(
	const RE::Projectile& a_projectile) const
{
	const auto& runtimeData = a_projectile.GetProjectileRuntimeData();
	if (!runtimeData.spell && !runtimeData.avEffect)
		return FindPhysicalProfile(a_projectile);
	if (runtimeData.spell && excludedMagicItems.contains(runtimeData.spell->GetFormID()))
		return std::nullopt;
	if (runtimeData.avEffect && excludedMagicEffects.contains(runtimeData.avEffect->GetFormID()))
		return std::nullopt;
	std::optional<ProjectileProfile> result;
	if (runtimeData.avEffect) {
		const auto found = magicEffectProfiles.find(runtimeData.avEffect->GetFormID());
		if (found != magicEffectProfiles.end())
			result = found->second;
	}
	const auto* base = a_projectile.GetProjectileBase();
	if (!result && runtimeData.spell) {
		const auto found = magicItemProfiles.find(runtimeData.spell->GetFormID());
		if (found != magicItemProfiles.end())
			result = found->second;
	}
	if (!result && base) {
		const auto found = projectileProfiles.find(base->GetFormID());
		if (found != projectileProfiles.end())
			result = found->second;
	}
	if (result && (runtimeData.explosion || (base && (base->data.explosionType ||
														 base->data.flags.all(RE::BGSProjectileData::BGSProjectileFlags::kExplosion)))))
		result->explosive = true;
	if (result && base) {
		const auto* explosion = runtimeData.explosion;
		if (!explosion && runtimeData.avEffect)
			explosion = runtimeData.avEffect->data.explosion;
		if (!explosion)
			explosion = base->data.explosionType;
		result->nativePhysics = (std::isfinite(base->data.force) && base->data.force > 0.0f) ||
		                        (explosion && std::isfinite(explosion->data.force) && explosion->data.force > 0.0f);
	}
	return result;
}

std::optional<ProjectileMagicWindRouter::ProjectileProfile> ProjectileMagicWindRouter::FindPhysicalProfile(
	const RE::Projectile& a_projectile) const
{
	const auto* base = a_projectile.GetProjectileBase();
	if (!base || WeaponThrowVRWind::IsOwnedProjectile(*base))
		return std::nullopt;
	auto profile = ClassifyProjectile(base);
	if (!profile)
		return std::nullopt;
	profile->explosive = profile->explosive || a_projectile.GetProjectileRuntimeData().explosion;
	profile->strength *= kPhysicalProjectileStrength;
	return profile;
}

void ProjectileMagicWindRouter::EmitCast(const PendingCast& a_cast) const
{
	const auto route = magicItemProfiles.find(a_cast.spellFormID);
	if (route == magicItemProfiles.end() || route->second.concentration || route->second.selfDelivery ||
		settings.launchStrength <= 0.0f)
		return;
	auto actor = a_cast.actor.get();
	if (!actor)
		return;
	if (shoutMagicItems.contains(a_cast.spellFormID) && Util::IsDragon(*actor))
		return;
	const float dragonScale = Util::IsDragon(*actor) ? settings.dragonStrength : 1.0f;
	const auto& profile = route->second;
	const auto source = WindField::MakeDirectionalWave(
		Util::GetMagicOrigin(*actor), Util::GetAimDirection(*actor),
		settings.launchStrength * dragonScale * profile.strength, profile.range,
		std::clamp(profile.radius * 1.5f, 120.0f, 600.0f), profile.propagationSpeed,
		profile.coneCosine, settings.decayTime);
	globals::features::wind.QueueTransientWindSource(source,
		Wind::TransientWindSourceOwner::ProjectileMagic,
		Wind::TransientWindSourcePriority::Flight);
}

void ProjectileMagicWindRouter::EmitImpact(const PendingImpact& a_impact)
{
	if (settings.impactStrength <= 0.0f)
		return;
	const float radius = std::clamp(a_impact.profile.radius * settings.radiusMultiplier,
		kMinimumRadius, kMaximumRadius);
	const auto source = WindField::MakeRadialWave(
		{ a_impact.position.x, a_impact.position.y, a_impact.position.z },
		GetHorizontalVelocityDirection(a_impact.velocity), settings.impactStrength * a_impact.profile.strength,
		radius, std::clamp(radius * 0.35f, 64.0f, 600.0f),
		std::clamp(a_impact.profile.propagationSpeed, 1400.0f, 4500.0f), settings.decayTime);
	globals::features::wind.QueueTransientWindSource(source,
		Wind::TransientWindSourceOwner::ProjectileMagic,
		Wind::TransientWindSourcePriority::Impact,
		a_impact.profile.nativePhysics ? Wind::TransientWindPhysics::Native : Wind::TransientWindPhysics::Wind);
	(a_impact.physical ? physicalImpactGusts : spellImpactGusts).fetch_add(1, std::memory_order_relaxed);
}

void ProjectileMagicWindRouter::AppendDiagnostics(nlohmann::json& a_json) const
{
	a_json["physicalImpactGusts"] = physicalImpactGusts.load(std::memory_order_relaxed);
	a_json["spellImpactGusts"] = spellImpactGusts.load(std::memory_order_relaxed);
	a_json["flightWakeSamples"] = flightWakeSamples.load(std::memory_order_relaxed);
	a_json["activeFlightWakes"] = activeFlightWakes.load(std::memory_order_relaxed);
	a_json["lastFlightSpeed"] = lastFlightSpeed.load(std::memory_order_relaxed);
}

bool ProjectileMagicWindRouter::AcceptImpactLocked(const RE::Projectile& a_projectile,
	const RE::NiPoint3& a_position)
{
	const auto projectileIdentity = reinterpret_cast<std::uintptr_t>(std::addressof(a_projectile));
	return WindImpactDedup::AcceptImpact(recentImpacts, projectileIdentity, a_position,
		kDuplicateWindow, kCrossImpactWindow, kBurstWindow, kMaximumSourcesPerBurst, kMaximumRecentImpacts);
}

void ProjectileMagicWindRouter::PublishHookSettings()
{
	enabledActive.store(settings.enabled, std::memory_order_release);
	physicalProjectilesActive.store(settings.physicalProjectiles, std::memory_order_release);
	flightWakesActive.store(settings.flightWakes, std::memory_order_release);
}

void ProjectileMagicWindRouter::SanitizeSettings()
{
	const Settings defaults{};
	settings.launchStrength = Util::ClampFinite(
		settings.launchStrength, kMinimumStrength, kMaximumStrength, defaults.launchStrength);
	settings.impactStrength = Util::ClampFinite(
		settings.impactStrength, kMinimumStrength, kMaximumStrength, defaults.impactStrength);
	settings.flightWakeStrength = Util::ClampFinite(
		settings.flightWakeStrength, kMinimumStrength, kMaximumStrength, defaults.flightWakeStrength);
	settings.dragonStrength = Util::ClampFinite(
		settings.dragonStrength, kMinimumStrength, kMaximumStrength, defaults.dragonStrength);
	settings.radiusMultiplier = Util::ClampFinite(settings.radiusMultiplier,
		kMinimumRadiusMultiplier, kMaximumRadiusMultiplier, defaults.radiusMultiplier);
	settings.decayTime = Util::ClampFinite(settings.decayTime,
		0.0f, WindField::kTransientImpulseMaximumDecayTime, defaults.decayTime);
}
