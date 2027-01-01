#include "PhysicalBlood.h"
#include "PrecisionTrailAPI.h"

#include "Features/ScreenSpacePhysicalParticles/NifPath.h"
#include "Features/ScreenSpacePhysicalParticles/ScreenSpacePhysicalParticles.h"
#include "Features/UnifiedWater.h"
#include "Globals.h"
#include "Utils/VersionedRelocation.h"

#include <algorithm>
#include <cmath>

namespace NifPath = ScreenSpacePhysicalParticles::NifPath;

namespace
{
	PhysicalBloodPrecision::Interface* precisionTrailAPI{};
	thread_local bool hitBloodSpawn{};
}

void PhysicalBlood::PostPostLoad()
{
	if (!globals::features::screenSpacePhysicalParticles.loaded) {
		loaded = false;
		hookFeatureEnabled.store(false, std::memory_order_release);
		failedLoadedMessage = T("feature.physical_blood.physical_particles_required", "Physical Blood requires Physical Particles");
		logger::error("[Physical Blood] Physical Particles is not loaded");
		return;
	}

	UnifiedWater::InstallSetupGeometryHook();
	UnifiedWater::SetPostSetupGeometryObserver([] {
		globals::features::physicalBlood.BindWaterShaderResources();
	});
	stl::write_vfunc<0x7, WaterRestoreGeometryHook>(RE::VTABLE_BSWaterShader[0]);
	InstallWaterDeathObserver();
	InstallPrecisionTrailObserver();

	stl::detour_thunk<ParticleEffectSpawnHook>(REL::RelocationID(29219, 30072));
	REL::Relocation<std::uintptr_t> createBlood{ REL::RelocationID(36682, 37690) };
	// Precision installs this call hook during plugin load; chain it at PostPostLoad.
	const auto bloodSpawnCall = createBlood.address() + Util::VersionedRelocation::Select<std::uintptr_t>(0xABD, 0xB39, 0xB49);
	const auto bloodSpawnOpcode = *reinterpret_cast<const std::uint8_t*>(bloodSpawnCall);
	if (bloodSpawnOpcode == 0xE8) {
		stl::write_thunk_call<HitBloodSpawnHook>(bloodSpawnCall);
		logger::debug("[Physical Blood] Installed blood spawn hook at 0x{:X}", bloodSpawnCall);
	} else {
		logger::warn("[Physical Blood] NIF hijacking unavailable at 0x{:X}: expected CALL, found 0x{:02X}", bloodSpawnCall, bloodSpawnOpcode);
	}
	stl::detour_thunk<BloodDecalHook>(REL::RelocationID(15029, 15203));
	logger::debug("[Physical Blood] Installed actor/world blood decal filter");

	REL::Relocation<std::uintptr_t> processHit{ REL::RelocationID(37673, 38627) };
	const auto callSite = processHit.address() + REL::Relocate(0x3C0, 0x4A8);
	const auto opcode = *reinterpret_cast<const std::uint8_t*>(callSite);

	if (opcode != 0xE8) {
		logger::critical(
			"[Physical Blood] Weapon-hit observer rejected at 0x{:X}: expected CALL, found 0x{:02X}",
			callSite,
			opcode);
		return;
	}

	stl::write_thunk_call<ActorProcessHitHook>(callSite);
	logger::debug("[Physical Blood] Installed chained Actor::ProcessHit hook at 0x{:X}", callSite);

	stl::write_vfunc<0x79, CharacterAnimationUpdateHook>(RE::VTABLE_Character[0]);
	stl::write_vfunc<0x79, PlayerAnimationUpdateHook>(RE::VTABLE_PlayerCharacter[0]);
	logger::debug("[Physical Blood] Installed chained actor attack-update observers");
}

void PhysicalBlood::WaterRestoreGeometryHook::thunk(RE::BSShader* a_shader, RE::BSRenderPass* a_pass, std::uint32_t a_flags)
{
	func(a_shader, a_pass, a_flags);
	globals::features::physicalBlood.RestoreWaterShaderResources();
}

void PhysicalBlood::BloodDecalHook::thunk(RE::BGSDecalManager* manager, RE::DECAL_CREATION_DATA& data, bool force, void* context)
{
	auto& blood = globals::features::physicalBlood;
	const bool blockBody = blood.hookSuppressBodyDecals.load();
	const bool blockMesh = blood.hookSuppressMeshDecals.load();
	if (blood.IsEnabled() && (blockBody || blockMesh)) {
		for (auto* texture : { data.texSet, data.texSet2 }) {
			if (!texture)
				continue;
			const auto* path = texture->GetTexturePath(RE::BSTextureSet::Texture::kDiffuse);
			if (path && NifPath::Normalize(path).find("blood") != std::string::npos) {
				const auto target = data.objRef.get();
				auto* owner = target ? target.get() : (data.avObj ? data.avObj->GetUserData() : nullptr);
				const bool isBody = owner && owner->As<RE::Actor>();
				if (isBody ? blockBody : blockMesh) {
					blood.suppressedBloodDecals.fetch_add(1, std::memory_order_relaxed);
					return;
				}
				break;
			}
		}
	}
	func(manager, data, force, context);
}

void PhysicalBlood::InstallPrecisionTrailObserver()
{
	if (precisionTrailAPI || globals::game::isVR)
		return;
	const auto module = REX::W32::GetModuleHandleW(L"Precision.dll");
	if (!module)
		return;
	using RequestAPI = void* (*)(std::uint8_t);
	const auto request = reinterpret_cast<RequestAPI>(REX::W32::GetProcAddress(module, "RequestPluginAPI"));
	if (!request)
		return;
	auto* api = static_cast<PhysicalBloodPrecision::Interface*>(request(0));
	if (!api)
		return;
	const auto result = api->AddPostHitCallback(SKSE::GetPluginHandle(),
		[](const PhysicalBloodPrecision::Hit& hit, const RE::HitData& data) {
			globals::features::physicalBlood.ObservePrecisionHit(
				hit.attacker, hit.target, hit.attackBody, data);
		});
	if (result == PhysicalBloodPrecision::Result::kOK) {
		precisionTrailAPI = api;
		logger::debug("[Physical Blood] Registered Precision blood-trail capsule observer");
	}
}

void PhysicalBlood::ObservePrecisionHit(RE::Actor* a_attacker, RE::TESObjectREFR* a_target,
	RE::hkpRigidBody* a_attackBody, const RE::HitData& a_hit)
{
	if (!IsEnabled() ||
		!hookWeaponTrailsEnabled.load(std::memory_order_acquire) ||
		!a_attacker || !a_target || !a_attackBody || !a_attacker->Is3DLoaded() ||
		a_hit.flags.any(RE::HitData::Flag::kBlocked, RE::HitData::Flag::kBash))
		return;
	if (a_hit.weapon && ScreenSpacePhysicalParticles::IsPhysicalMeleeWeapon(*a_hit.weapon))
		return;
	if (!TargetBleeds(a_target->As<RE::Actor>()))
		return;
	ScreenSpacePhysicalParticles::AttackTrailSource source{};
	if (ScreenSpacePhysicalParticles::ResolveAttackCapsule(*a_attacker, *a_attackBody, source))
		static_cast<void>(QueueWeaponTrailActivation(*a_attacker, 0,
			a_hit.flags.any(RE::HitData::Flag::kLeftHand) ? 1U : 0U, source));
}

RE::BSTempEffectParticle* PhysicalBlood::HitBloodSpawnHook::thunk(
	RE::TESObjectCELL* cell, float lifetime, const char* model,
	RE::NiPoint3& direction, RE::NiPoint3& position, float scale,
	std::uint32_t flags, RE::NiAVObject* target)
{
	struct Restore
	{
		bool previous{ hitBloodSpawn };
		~Restore() { hitBloodSpawn = previous; }
	} restore;
	hitBloodSpawn = true;
	return func(cell, lifetime, model, direction, position, scale, flags, target);
}

RE::BSTempEffectParticle* PhysicalBlood::ParticleEffectSpawnHook::thunk(
	RE::TESObjectCELL* a_cell,
	float a_lifetime,
	const char* a_modelName,
	const RE::NiMatrix3& a_rotation,
	const RE::NiPoint3& a_position,
	float a_scale,
	std::uint32_t a_flags,
	RE::NiAVObject* a_target)
{
	auto& feature = globals::features::physicalBlood;
	const bool suppressOriginal =
		hitBloodSpawn && a_modelName && feature.HandleEffectSpawn(a_position, a_rotation.GetVectorZ(), a_modelName);
	if (suppressOriginal)
		return nullptr;
	return func(a_cell, a_lifetime, a_modelName, a_rotation, a_position, a_scale, a_flags, a_target);
}

void PhysicalBlood::ActorProcessHitHook::thunk(RE::Actor* a_target, RE::HitData& a_hitData)
{
	auto& feature = globals::features::physicalBlood;

	try {
		if (feature.IsEnabled()) {
			auto aggressor = a_hitData.aggressor.get();
			static_cast<void>(feature.HandleResolvedHit(
				a_hitData, aggressor.get(), a_target));
		}
	} catch (const std::exception& e) {
		logger::error("[Physical Blood] Hit capture failed: {}", e.what());
	} catch (...) {
		logger::error("[Physical Blood] Hit capture failed with an unknown exception");
	}

	func(a_target, a_hitData);
}

void PhysicalBlood::CharacterAnimationUpdateHook::thunk(
	RE::Character* a_actor,
	RE::BSAnimationUpdateData& a_data)
{
	func(a_actor, a_data);
	globals::features::physicalBlood.ObserveActorUpdate(a_actor);
}

void PhysicalBlood::PlayerAnimationUpdateHook::thunk(
	RE::PlayerCharacter* a_actor,
	RE::BSAnimationUpdateData& a_data)
{
	func(a_actor, a_data);
	globals::features::physicalBlood.ObserveActorUpdate(a_actor);
}

std::uint32_t PhysicalBlood::NextRandom() noexcept
{
	auto current = nextSeed.load(std::memory_order_relaxed);
	for (;;) {
		auto next = current;
		next ^= next << 13;
		next ^= next >> 17;
		next ^= next << 5;
		if (nextSeed.compare_exchange_weak(
				current, next, std::memory_order_relaxed, std::memory_order_relaxed)) {
			return next;
		}
	}
}

bool PhysicalBlood::TargetBleeds(const RE::Actor* a_target) noexcept
{
	if (!a_target)
		return false;
	const auto* actorBase = a_target->GetActorBase();
	const auto* race = a_target->GetRace();
	return actorBase && actorBase->Bleeds() && race &&
	       race->data.flags.none(RE::RACE_DATA::Flag::kDontShowWeaponBlood) &&
	       race->data.flags.none(RE::RACE_DATA::Flag::kDontShowBloodSpray);
}

bool PhysicalBlood::HandleResolvedHit(
	const RE::HitData& a_hitData,
	RE::Actor* a_aggressor,
	RE::Actor* a_target)
{
	if (!a_aggressor || !a_target)
		return false;

	if (!a_target->Is3DLoaded() ||
		a_hitData.flags.any(RE::HitData::Flag::kBlocked))
		return false;

	const auto isBash = a_hitData.flags.any(RE::HitData::Flag::kBash);
	const auto isMeleeWeapon = a_hitData.weapon && a_hitData.weapon->IsMelee();
	const auto isUnarmedAttack = !a_hitData.weapon && a_hitData.attackData && !a_hitData.attackDataSpell;
	if (!isMeleeWeapon && !isUnarmedAttack && !isBash)
		return false;

	const auto weaponType = isMeleeWeapon ?
	                            a_hitData.weapon->GetWeaponType() :
	                            RE::WEAPON_TYPE::kHandToHandMelee;
	const bool hasPhysicalMeleeWeapon = isMeleeWeapon &&
	                                    weaponType != RE::WEAPON_TYPE::kHandToHandMelee;
	if (hasPhysicalMeleeWeapon && !isBash &&
		hookWeaponTrailsEnabled.load(std::memory_order_acquire) &&
		TargetBleeds(a_target)) {
		const bool twoHanded = weaponType == RE::WEAPON_TYPE::kTwoHandSword ||
		                       weaponType == RE::WEAPON_TYPE::kTwoHandAxe;
		std::size_t handIndex{};
		if (!twoHanded && a_hitData.flags.any(RE::HitData::Flag::kLeftHand))
			handIndex = 1U;
		static_cast<void>(QueueWeaponTrailActivation(
			*a_aggressor, a_hitData.weapon->GetFormID(), handIndex));
	} else if (!hasPhysicalMeleeWeapon && !isBash &&
			   hookWeaponTrailsEnabled.load(std::memory_order_acquire) && TargetBleeds(a_target)) {
		const bool leftHand = a_hitData.flags.any(RE::HitData::Flag::kLeftHand);
		ScreenSpacePhysicalParticles::AttackTrailSource source{};
		if (ScreenSpacePhysicalParticles::ResolveUnarmedTrailSource(
				*a_aggressor, a_hitData.hitPosition, leftHand, source))
			static_cast<void>(QueueWeaponTrailActivation(*a_aggressor, 0, leftHand ? 1U : 0U, source));
	}

	return true;
}

bool PhysicalBlood::HandleEffectSpawn(
	const RE::NiPoint3& a_position,
	const RE::NiPoint3& a_direction,
	std::string_view a_modelName)
{
	if (!IsEnabled() ||
		!hookNifHijackingEnabled.load(std::memory_order_acquire)) {
		return false;
	}
	const auto normalized = NifPath::Normalize(a_modelName);
	if (!IsValidNifPath(normalized))
		return false;
	const auto filename = NifPath::Filename(normalized);

	EmissionSettings emission{};
	bool suppressOriginal{};
	std::uint32_t profilePayloadID{};
	if (const auto profiles = LoadBloodMeshProfiles()) {
		auto matched = profiles->end();
		for (auto it = profiles->begin(); it != profiles->end(); ++it) {
			if (it->matchMode == NifMatchMode::kExactPath && it->modelPath == normalized) {
				matched = it;
				break;
			}
		}
		if (matched == profiles->end()) {
			for (auto it = profiles->begin(); it != profiles->end(); ++it) {
				if (it->matchMode == NifMatchMode::kFilename && NifPath::Filename(it->modelPath) == filename) {
					matched = it;
					break;
				}
			}
		}
		if (matched == profiles->end())
			return false;

		if (!matched->enabled)
			return false;
		emission = matched->emission;
		suppressOriginal = matched->suppressOriginal;
		profilePayloadID = static_cast<std::uint32_t>(
			std::distance(profiles->begin(), matched) + 1);
	} else {
		return false;
	}

	const auto direction = NormalizeDirection(a_direction);
	if (!IsEnabled() ||
		!hookNifHijackingEnabled.load(std::memory_order_acquire))
		return false;
	const float reverse = hookReverseSprayFraction.load();
	auto backward = emission;
	backward.particlesPerHit = static_cast<int>(std::round(emission.particlesPerHit * reverse));
	emission.particlesPerHit -= backward.particlesPerHit;
	backward.ribbonsPerHit = static_cast<int>(std::round(emission.ribbonsPerHit * reverse));
	emission.ribbonsPerHit -= backward.ribbonsPerHit;
	bool queued = QueueSharedBurst(a_position, direction, NextRandom(), profilePayloadID, emission);
	queued |= QueueSharedBurst(a_position, -direction, NextRandom(), profilePayloadID, backward);
	return queued && suppressOriginal;
}

bool PhysicalBlood::EmitDiagnosticNif()
{
	auto* player = globals::game::player;
	if (!player || !player->Is3DLoaded() || !HitBloodSpawnHook::func.address())
		return false;
	auto direction = RE::NiPoint3{ 1, 0, .2F };
	auto position = player->GetPosition() + RE::NiPoint3{ -60, 120, 100 };
	HitBloodSpawnHook::thunk(player->GetParentCell(), 1.0F,
		"effects\\impacteffects\\bloodsprayimpact01.nif", direction, position, 1.0F, 7, nullptr);
	return true;
}
