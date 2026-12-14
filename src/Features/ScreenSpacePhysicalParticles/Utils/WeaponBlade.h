#pragma once

#include <RE/Skyrim.h>
#include <cstddef>
#include <cstdint>

namespace ScreenSpacePhysicalParticles
{
	/// Shortest resolved blade worth emitting along; anything shorter is weapon-node noise.
	inline constexpr float kMinimumBladeLength = 4.0F;

	struct WeaponBladeSegment
	{
		RE::NiPoint3 base{}, tip{};
		bool modelChanged{};
	};

	struct WeaponBladeCache
	{
		RE::NiPoint3 localBase{}, localTip{};
		RE::NiPointer<RE::NiAVObject> weaponNode;
		std::uintptr_t rootIdentity{};
		std::uintptr_t modelIdentity{};
		bool hasLocalBlade{};
	};

	struct AttackTrailSource
	{
		RE::BSFixedString nodeName;
		RE::NiPoint3 localBase{}, localTip{};
		bool precisionCapsule{};
	};

	bool ResolveAttackCapsule(RE::Actor& a_actor, RE::hkpRigidBody& a_body,
		AttackTrailSource& a_result);

	bool ResolveUnarmedTrailSource(RE::Actor& a_actor, const RE::NiPoint3& a_hitPosition,
		bool a_leftHand, AttackTrailSource& a_result);

	bool ResolveAttackTrail(RE::Actor& a_actor, const AttackTrailSource& a_source,
		float a_length, WeaponBladeCache& a_cache, WeaponBladeSegment& a_result);

	[[nodiscard]] bool IsPhysicalMeleeWeapon(const RE::TESObjectWEAP& a_weapon) noexcept;

	bool ResolveWeaponBlade(RE::Actor& a_actor, std::size_t a_handIndex,
		std::uint32_t a_weaponFormID, float a_length,
		WeaponBladeCache& a_cache, WeaponBladeSegment& a_result, bool diagnostic = false);
}
