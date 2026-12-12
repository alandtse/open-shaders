#include "WeaponBlade.h"

#include "Utils/ActorUtils.h"
#include "Utils/MathUtils.h"
#include <algorithm>
#include <cmath>
#include <limits>

namespace ScreenSpacePhysicalParticles
{
	[[nodiscard]] bool IsPhysicalMeleeWeapon(
		const RE::TESObjectWEAP& a_weapon) noexcept
	{
		return a_weapon.IsMelee() &&
		       a_weapon.GetWeaponType() != RE::WEAPON_TYPE::kHandToHandMelee;
	}

	namespace
	{
		constexpr float kMinimumBladeLength = 4.0F;
		struct ProjectedBladeBounds
		{
			float minimum{ (std::numeric_limits<float>::max)() };
			float maximum{ (std::numeric_limits<float>::lowest)() };
			std::uint32_t geometryCount{};
		};

		[[nodiscard]] RE::BIPED_OBJECT WeaponBipedSlot(
			const RE::TESObjectWEAP& a_weapon) noexcept
		{
			switch (a_weapon.GetWeaponType()) {
			case RE::WEAPON_TYPE::kOneHandSword:
				return RE::BIPED_OBJECT::kOneHandSword;
			case RE::WEAPON_TYPE::kOneHandDagger:
				return RE::BIPED_OBJECT::kOneHandDagger;
			case RE::WEAPON_TYPE::kOneHandAxe:
				return RE::BIPED_OBJECT::kOneHandAxe;
			case RE::WEAPON_TYPE::kOneHandMace:
				return RE::BIPED_OBJECT::kOneHandMace;
			case RE::WEAPON_TYPE::kTwoHandSword:
			case RE::WEAPON_TYPE::kTwoHandAxe:
				return RE::BIPED_OBJECT::kTwoHandMelee;
			default:
				return RE::BIPED_OBJECT::kNone;
			}
		}

		[[nodiscard]] bool ContainsSceneObject(
			RE::NiAVObject* a_root,
			RE::NiAVObject* a_candidate)
		{
			for (auto* node = a_candidate; node; node = node->parent) {
				if (node == a_root)
					return true;
			}
			return false;
		}

		// Rendering rebases first-person world matrices to player origin; root local transform retains world placement.
		bool ResolveWorldTransform(const RE::NiAVObject& node,
			const RE::NiAVObject* firstPersonRoot, RE::NiTransform& result)
		{
			if (!firstPersonRoot) {
				result = node.world;
				return true;
			}
			result = {};
			const auto* current = &node;
			for (unsigned depth = 0; current && depth < 64; ++depth, current = current->parent) {
				if (current == firstPersonRoot) {
					result = current->local * result;
					return true;
				}
				result = current->local * result;
			}
			return false;
		}

		[[nodiscard]] RE::NiAVObject* ResolveWeaponModelRoot(
			RE::Actor& a_actor,
			RE::TESObjectWEAP& a_weapon,
			RE::NiAVObject* a_weaponNode, bool firstPerson)
		{
			const auto slot = WeaponBipedSlot(a_weapon);
			if (slot != RE::BIPED_OBJECT::kNone) {
				const auto& biped = a_actor.GetBiped(firstPerson);
				if (biped) {
					auto* clone = biped->objects[slot].partClone.get();
					if (clone && (ContainsSceneObject(a_weaponNode, clone) ||
									 (!a_weaponNode && biped->objects[slot].item == &a_weapon)))
						return clone;
				}
			}
			return a_weaponNode;
		}

		[[nodiscard]] bool ProjectWeaponGeometry(
			RE::NiAVObject* a_modelRoot,
			const RE::NiAVObject* firstPersonRoot,
			const RE::NiPoint3& a_axisOrigin,
			const RE::NiPoint3& a_axis,
			ProjectedBladeBounds& a_result)
		{
			if (!a_modelRoot)
				return false;
			RE::BSVisit::TraverseScenegraphGeometries(
				a_modelRoot,
				[&](RE::BSGeometry* a_geometry) {
					if (!a_geometry)
						return RE::BSVisit::BSVisitControl::kContinue;
					auto worldCenter = a_geometry->worldBound.center;
					auto radius = std::abs(a_geometry->worldBound.radius);
					if (firstPersonRoot) {
						RE::NiTransform pose;
						if (!ResolveWorldTransform(*a_geometry, firstPersonRoot, pose))
							return RE::BSVisit::BSVisitControl::kContinue;
						const auto& bound = a_geometry->GetModelData().modelBound;
						worldCenter = pose * bound.center;
						radius = std::abs(bound.radius * pose.scale);
					}
					if (!std::isfinite(worldCenter.x) || !std::isfinite(worldCenter.y) ||
						!std::isfinite(worldCenter.z) || !std::isfinite(radius) ||
						radius <= Util::kMinimumBoundRadius) {
						return RE::BSVisit::BSVisitControl::kContinue;
					}
					const auto center = (worldCenter - a_axisOrigin).Dot(a_axis);
					if (!std::isfinite(center))
						return RE::BSVisit::BSVisitControl::kContinue;
					a_result.minimum = std::min(a_result.minimum, center - radius);
					a_result.maximum = std::max(a_result.maximum, center + radius);
					++a_result.geometryCount;
					return RE::BSVisit::BSVisitControl::kContinue;
				});
			return a_result.geometryCount != 0 && std::isfinite(a_result.minimum) &&
			       std::isfinite(a_result.maximum) &&
			       a_result.maximum - a_result.minimum >= kMinimumBladeLength;
		}

		[[nodiscard]] float FallbackBladeLength(
			const RE::TESObjectWEAP& a_weapon) noexcept
		{
			switch (a_weapon.GetWeaponType()) {
			case RE::WEAPON_TYPE::kOneHandDagger:
				return 52.0F;
			case RE::WEAPON_TYPE::kOneHandSword:
				return 92.0F;
			case RE::WEAPON_TYPE::kOneHandAxe:
				return 76.0F;
			case RE::WEAPON_TYPE::kOneHandMace:
				return 68.0F;
			case RE::WEAPON_TYPE::kTwoHandSword:
				return 132.0F;
			case RE::WEAPON_TYPE::kTwoHandAxe:
				return 116.0F;
			default:
				return 0.0F;
			}
		}

		bool CapsuleEndpoints(const RE::hkpRigidBody& a_body, const RE::NiAVObject& a_node,
			RE::NiPoint3& a_base, RE::NiPoint3& a_tip)
		{
			const auto* shape = a_body.GetShape();
			if (!shape || shape->type != RE::hkpShapeType::kCapsule)
				return false;
			const auto& capsule = *static_cast<const RE::hkpCapsuleShape*>(shape);
			const float scale = RE::bhkWorld::GetWorldScaleInverse();
			if (!std::isfinite(scale) || scale <= 0.0F ||
				!std::isfinite(capsule.radius) || capsule.radius < 0.0F)
				return false;
			const auto a = Util::ToArray(capsule.vertexA);
			const auto b = Util::ToArray(capsule.vertexB);
			a_base = a_node.world.translate + a_node.world.rotate * RE::NiPoint3{ a[0] * scale, a[1] * scale, a[2] * scale };
			a_tip = a_node.world.translate + a_node.world.rotate * RE::NiPoint3{ b[0] * scale, b[1] * scale, b[2] * scale };
			if (!Util::IsFinite(a_base) || !Util::IsFinite(a_tip))
				return false;
			if (a_base.GetSquaredDistance(a_tip) < kMinimumBladeLength * kMinimumBladeLength) {
				const auto center = (a_base + a_tip) * 0.5F;
				const auto halfLength = std::max(capsule.radius * scale, kMinimumBladeLength * 0.5F);
				const auto axis = a_node.world.rotate * RE::NiPoint3{ 0.0F, halfLength, 0.0F };
				a_base = center - axis;
				a_tip = center + axis;
			}
			return Util::IsFinite(a_base) && Util::IsFinite(a_tip);
		}
	}

	bool ResolveAttackCapsule(RE::Actor& a_actor, RE::hkpRigidBody& a_body,
		AttackTrailSource& a_result)
	{
		auto* root = a_actor.Get3D(false);
		if (!root)
			return false;
		RE::NiAVObject* collisionNode{};
		RE::BSVisit::TraverseScenegraphCollision(root, [&](RE::bhkNiCollisionObject* collision) {
			if (collision && collision->body && collision->body->referencedObject.get() == &a_body) {
				collisionNode = collision->sceneObject;
				return RE::BSVisit::BSVisitControl::kStop;
			}
			return RE::BSVisit::BSVisitControl::kContinue;
		});
		if (!collisionNode)
			return false;
		RE::NiPoint3 base{}, tip{};
		if (!CapsuleEndpoints(a_body, *collisionNode, base, tip))
			return false;
		auto* bone = collisionNode->parent;
		while (bone && bone != root && bone->name.empty())
			bone = bone->parent;
		if (!bone || bone == root || std::abs(bone->world.scale) < Util::kNearZeroScaleEpsilon)
			return false;
		if (base.GetSquaredDistance(bone->world.translate) > tip.GetSquaredDistance(bone->world.translate))
			std::swap(base, tip);
		const auto inverse = bone->world.Invert();
		a_result = { bone->name, inverse * base, inverse * tip, true };
		return Util::IsFinite(a_result.localBase) && Util::IsFinite(a_result.localTip);
	}

	bool ResolveUnarmedTrailSource(RE::Actor& a_actor, const RE::NiPoint3& a_hitPosition,
		bool a_leftHand, AttackTrailSource& a_result)
	{
		const auto* camera = a_actor.IsPlayerRef() ? globals::game::playerCamera : nullptr;
		auto* root = a_actor.Get3D(camera && camera->IsInFirstPerson());
		if (!root || !Util::IsFinite(a_hitPosition))
			return false;
		static const RE::BSFixedString rightHand{ "NPC R Hand [RHnd]" };
		static const RE::BSFixedString leftHand{ "NPC L Hand [LHnd]" };
		static const RE::BSFixedString head{ "NPC Head [Head]" };
		static const RE::BSFixedString names[]{
			"NPC R FrontFoot [Rft ]", "NPC L FrontFoot [Lft ]", "NPC R FrontPaw [RFPw]",
			"NPC L FrontPaw [LFPw]", "NPC Jaw [Jaw ]", "NPC Head", "Head", "Bip01 Head"
		};
		auto* bone = root->GetObjectByName(a_leftHand ? leftHand : rightHand);
		float nearest = bone ? bone->world.translate.GetSquaredDistance(a_hitPosition) : (std::numeric_limits<float>::max)();
		const auto consider = [&](const RE::BSFixedString& name) {
			if (auto* candidate = root->GetObjectByName(name)) {
				const auto distance = candidate->world.translate.GetSquaredDistance(a_hitPosition);
				if (std::isfinite(distance) && distance < nearest) {
					bone = candidate;
					nearest = distance;
				}
			}
		};
		consider(head);
		for (const auto& name : names)
			consider(name);
		if (!bone || std::abs(bone->world.scale) < Util::kNearZeroScaleEpsilon)
			return false;
		RE::NiPoint3 base{}, tip{};
		const auto* collision = bone->collisionObject ? bone->collisionObject->AsBhkNiCollisionObject() : nullptr;
		auto* body = collision && collision->body ? collision->body->AsBhkRigidBody() : nullptr;
		if (body && body->GetRigidBody() && CapsuleEndpoints(*body->GetRigidBody(), *bone, base, tip)) {
			if (base.GetSquaredDistance(bone->world.translate) > tip.GetSquaredDistance(bone->world.translate))
				std::swap(base, tip);
			const auto inverse = bone->world.Invert();
			a_result = { bone->name, inverse * base, inverse * tip };
		} else {
			a_result = { bone->name, { 0.0F, -3.0F, 0.0F }, { 0.0F, 3.0F, 0.0F } };
		}
		return true;
	}

	bool ResolveAttackTrail(RE::Actor& a_actor, const AttackTrailSource& a_source,
		float a_length, WeaponBladeCache& a_cache, WeaponBladeSegment& a_result)
	{
		const auto* camera = a_actor.IsPlayerRef() ? globals::game::playerCamera : nullptr;
		const bool firstPerson = camera && camera->IsInFirstPerson();
		auto* root = a_actor.Get3D(firstPerson);
		if (!root || a_source.nodeName.empty() || a_length <= 0.0F)
			return false;
		const auto rootIdentity = reinterpret_cast<std::uintptr_t>(root);
		const bool changed = !a_cache.weaponNode || a_cache.rootIdentity != rootIdentity ||
		                     !ContainsSceneObject(root, a_cache.weaponNode.get());
		auto* bone = changed ? root->GetObjectByName(a_source.nodeName) : a_cache.weaponNode.get();
		if (!bone)
			return false;
		RE::NiTransform pose;
		if (!ResolveWorldTransform(*bone, firstPerson ? root : nullptr, pose))
			return false;
		a_result.base = pose * a_source.localBase;
		a_result.tip = pose * a_source.localTip;
		if (!Util::IsFinite(a_result.base) || !Util::IsFinite(a_result.tip))
			return false;
		auto direction = a_result.tip - a_result.base;
		const auto length = direction.Unitize();
		if (length < kMinimumBladeLength)
			return false;
		a_result.base = a_result.tip - direction * std::min(length, a_length);
		a_result.modelChanged = changed;
		a_cache.weaponNode.reset(bone);
		a_cache.rootIdentity = rootIdentity;
		return true;
	}

	bool ResolveWeaponBlade(
		RE::Actor& a_actor, std::size_t a_handIndex, std::uint32_t a_weaponFormID,
		float a_length, WeaponBladeCache& a_trail, WeaponBladeSegment& a_result, bool diagnostic)
	{
		const auto reject = [&](const char* reason) {
			if (diagnostic)
				logger::info("SSPP blade probe rejected: {}", reason);
			return false;
		};
		if (a_handIndex >= 2 || a_length <= 0.0F)
			return reject("hand/length");
		const bool leftHand = a_handIndex == 1;
		auto* equipped = a_actor.GetEquippedObject(leftHand);
		auto* weapon = equipped ? equipped->As<RE::TESObjectWEAP>() : nullptr;
		if (!weapon || weapon->GetFormID() != a_weaponFormID ||
			!IsPhysicalMeleeWeapon(*weapon)) {
			return reject("equipped melee weapon");
		}

		const bool isPlayer = a_actor.IsPlayerRef();
		auto* camera = isPlayer ? globals::game::playerCamera : nullptr;
		const bool firstPerson = camera && camera->IsInFirstPerson();
		auto* root = a_actor.Get3D(firstPerson);
		if (!root)
			return reject("camera skeleton missing");
		if (diagnostic) {
			const auto& biped = a_actor.GetBiped(firstPerson);
			const auto slot = WeaponBipedSlot(*weapon);
			const auto* object = biped && slot != RE::BIPED_OBJECT::kNone ? &biped->objects[slot] : nullptr;
			logger::info("SSPP blade probe: first={} weapon={:08X} type={} length={} root={:X} name={} world=({}, {}, {}) local=({}, {}, {}) biped={:X} slot={} clone={:X} item={:08X}",
				firstPerson, weapon->GetFormID(), static_cast<int>(weapon->GetWeaponType()), a_length,
				reinterpret_cast<std::uintptr_t>(root), root->name.c_str(), root->world.translate.x, root->world.translate.y, root->world.translate.z,
				root->local.translate.x, root->local.translate.y, root->local.translate.z,
				reinterpret_cast<std::uintptr_t>(biped.get()), static_cast<int>(slot),
				object ? reinterpret_cast<std::uintptr_t>(object->partClone.get()) : 0,
				object && object->item ? object->item->GetFormID() : 0);
		}
		static const RE::BSFixedString rightNodeName{ "WEAPON" };
		static const RE::BSFixedString leftNodeName{ "SHIELD" };
		const auto rootIdentity = reinterpret_cast<std::uintptr_t>(root);
		const bool attachmentChanged = !a_trail.hasLocalBlade ||
		                               a_trail.rootIdentity != rootIdentity ||
		                               !a_trail.weaponNode ||
		                               !ContainsSceneObject(root, a_trail.weaponNode.get());
		auto* weaponNode = attachmentChanged ?
		                       root->GetObjectByName(leftHand ? leftNodeName : rightNodeName) :
		                       a_trail.weaponNode.get();
		auto* modelRoot = ResolveWeaponModelRoot(a_actor, *weapon, weaponNode, firstPerson);
		if (diagnostic)
			logger::info("SSPP blade probe: attachment={:X} model={:X} modelName={} inRoot={}",
				reinterpret_cast<std::uintptr_t>(weaponNode), reinterpret_cast<std::uintptr_t>(modelRoot),
				modelRoot ? modelRoot->name.c_str() : "<missing>", ContainsSceneObject(root, modelRoot));
		if (!modelRoot || !ContainsSceneObject(root, modelRoot))
			return reject("model outside camera skeleton");
		if (!weaponNode)
			weaponNode = modelRoot;
		const auto* firstPersonRoot = firstPerson ? root : nullptr;
		RE::NiTransform weaponPose;
		if (!ResolveWorldTransform(*weaponNode, firstPersonRoot, weaponPose) ||
			!std::isfinite(weaponPose.scale) || std::abs(weaponPose.scale) < Util::kNearZeroScaleEpsilon)
			return reject("attachment transform");
		const auto modelIdentity = reinterpret_cast<std::uintptr_t>(modelRoot);
		const bool modelChanged = attachmentChanged || a_trail.modelIdentity != modelIdentity;
		if (modelChanged) {
			RE::NiTransform modelPose;
			if (!ResolveWorldTransform(*modelRoot, firstPersonRoot, modelPose))
				return reject("model transform");
			auto bladeAxis =
				modelPose.rotate * RE::NiPoint3{ 0.0F, 1.0F, 0.0F };
			if (bladeAxis.Unitize() <= Util::kMinimumAxisLength)
				return reject("blade axis");

			RE::NiPoint3 worldBase{};
			RE::NiPoint3 worldTip{};
			ProjectedBladeBounds projected{};
			const auto axisOrigin = modelPose.translate;
			if (ProjectWeaponGeometry(modelRoot, firstPersonRoot, axisOrigin, bladeAxis, projected)) {
				if (diagnostic)
					logger::info("SSPP blade probe: geometries={} projection=[{}, {}] origin=({}, {}, {}) axis=({}, {}, {}) scale={}",
						projected.geometryCount, projected.minimum, projected.maximum, axisOrigin.x, axisOrigin.y, axisOrigin.z,
						bladeAxis.x, bladeAxis.y, bladeAxis.z, weaponPose.scale);
				const auto coverage = std::min(
					a_length,
					projected.maximum - projected.minimum);
				if (coverage < kMinimumBladeLength)
					return reject("projected length below minimum");
				worldTip = axisOrigin + bladeAxis * projected.maximum;
				worldBase = worldTip - bladeAxis * coverage;
			} else {
				if (diagnostic)
					logger::info("SSPP blade probe: model bounds unavailable; using weapon record bounds");
				const auto& bounds = weapon->boundData;
				float minimumY = static_cast<float>(bounds.boundMin.y);
				float maximumY = static_cast<float>(bounds.boundMax.y);
				float centerX = 0.5F * static_cast<float>(
										   bounds.boundMin.x + bounds.boundMax.x);
				float centerZ = 0.5F * static_cast<float>(
										   bounds.boundMin.z + bounds.boundMax.z);
				if (!std::isfinite(minimumY) || !std::isfinite(maximumY) ||
					maximumY - minimumY < kMinimumBladeLength ||
					std::abs(maximumY) > 1024.0F || std::abs(minimumY) > 1024.0F) {
					minimumY = 0.0F;
					maximumY = FallbackBladeLength(*weapon);
					centerX = 0.0F;
					centerZ = 0.0F;
				}
				const auto worldScale = std::max(
					std::abs(weaponPose.scale), Util::kCoarsestDivisionEpsilon);
				const auto guardY = std::max(minimumY, 0.0F);
				const auto localCoverage = std::min(
					a_length / worldScale,
					std::max(maximumY - guardY, 0.0F));
				if (localCoverage < kMinimumBladeLength / worldScale)
					return reject("fallback length below minimum");
				worldBase = weaponPose * RE::NiPoint3{
					centerX, maximumY - localCoverage, centerZ
				};
				worldTip = weaponPose * RE::NiPoint3{
					centerX, maximumY, centerZ
				};
			}
			if (!Util::IsFinite(worldBase) || !Util::IsFinite(worldTip) ||
				worldBase.GetSquaredDistance(worldTip) <
					kMinimumBladeLength * kMinimumBladeLength) {
				return reject("prepared endpoints invalid");
			}
			const auto inverseWeapon = weaponPose.Invert();
			a_trail.localBase = inverseWeapon * worldBase;
			a_trail.localTip = inverseWeapon * worldTip;
			a_trail.weaponNode = RE::NiPointer<RE::NiAVObject>{ weaponNode };
			a_trail.rootIdentity = rootIdentity;
			a_trail.modelIdentity = modelIdentity;
			a_trail.hasLocalBlade = true;
		}

		a_result.base = weaponPose * a_trail.localBase;
		a_result.tip = weaponPose * a_trail.localTip;
		a_result.modelChanged = modelChanged;
		const bool valid = Util::IsFinite(a_result.base) && Util::IsFinite(a_result.tip) &&
		                   a_result.base.GetSquaredDistance(a_result.tip) >=
		                       kMinimumBladeLength * kMinimumBladeLength;
		return valid || reject("sampled endpoints invalid");
	}

}
