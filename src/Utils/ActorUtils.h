

#pragma once
#include "RE/Skyrim.h"
#include "Utils/BoundPoints.h"
#include <array>
#include <functional>
#include <span>
#include <string>
#include <vector>

// Forward declarations for Skyrim types
namespace RE
{
	class bhkNiCollisionObject;
	class hkpShape;
	class NiPoint3;
	class BGSKeyword;
}

namespace Util
{
	/**
	 * @brief Returns whether the actor has a dragon race keyword or dragon behavior graph.
	 * @param a_dragonKeyword Pre-resolved ActorTypeDragon keyword to check by pointer instead
	 *  of by string; falls back to the string/behavior-graph checks when null.
	 */
	[[nodiscard]] bool IsDragon(const RE::Actor& a_actor, const RE::BGSKeyword* a_dragonKeyword = nullptr);

	/** @brief Returns the actor's visual-root position with a bounded actor-position fallback. */
	[[nodiscard]] float3 GetVisualOrigin(RE::Actor& a_actor) noexcept;

	/** @brief Returns the actor's magic-node position with an upper-body fallback. */
	[[nodiscard]] float3 GetMagicOrigin(RE::Actor& a_actor) noexcept;

	/** @brief Returns the actor's normalized aim direction in Skyrim's Z-up world space. */
	[[nodiscard]] float3 GetAimDirection(RE::Actor& a_actor) noexcept;

	/** @brief A Havok or Gamebryo point as the float3 the shaders and constant buffers use. */
	inline float3 ToFloat3(const RE::NiPoint3& a_point)
	{
		return { a_point.x, a_point.y, a_point.z };
	}

	/** @brief The four lanes of a Havok vector as floats. */
	inline std::array<float, 4> ToArray(const RE::hkVector4& a_vector)
	{
		alignas(16) std::array<float, 4> values;
		_mm_store_ps(values.data(), a_vector.quad);
		return values;
	}

	/** @brief World-space capsule used to approximate an actor collision shape. */
	struct ShapeCollisionCapsule
	{
		RE::NiPoint3 pointA;
		RE::NiPoint3 pointB;
		float radius;
	};

	/**
	 * @brief Extracts a world-space capsule from a collision object.
	 *
	 * Native capsules retain their endpoints and radius. Other supported shapes
	 * are returned as degenerate capsules with coincident endpoints.
	 * @param collisionObj Collision object whose Havok shape is queried.
	 * @param capsule Resulting world-space collision capsule.
	 * @return True when a supported shape was extracted.
	 */
	bool GetShapeCollisionCapsule(RE::bhkNiCollisionObject* collisionObj, ShapeCollisionCapsule& capsule);

	/**
	 * @brief Reduces a rigid body's shape to world-space capsules, so each part of a weapon is covered by its own capsule.
	 * @details A capsule shape is used as it is. Any other shape, such as a box or convex hull, becomes a capsule along the longest
	 *          side of its bounds in the body's own frame, with the mean of the other two half sides as its radius, so a haft or a
	 *          blade stays long and thin. A shape list gives one capsule per child, such as one for an axe's haft and one for its
	 *          head, or a single capsule from the bounding box it keeps when it has more children than a_capsules holds.
	 * @param a_body Rigid body that is in a physics world.
	 * @param a_capsules Receives the capsules.
	 * @return How many entries of a_capsules were filled.
	 */
	size_t GetRigidBodyCapsules(RE::bhkRigidBody* a_body, std::span<ShapeCollisionCapsule> a_capsules);

	/**
	 * @brief World-space points that bound an actor's current pose.
	 *
	 * The corners of the actor's authored local box carried by its root transform, or of its root
	 * bounding sphere as a cube when that box is unusable. With a_includeSkeleton the corners of the
	 * box around its skeleton joints, grown by a_jointMargin, are added too, so a swung limb outside
	 * the rest-pose box stays covered. A dead or ragdolled actor keeps an upright root while its
	 * bones lie flat, so its bound is the joint box alone. The joints cost a scenegraph walk, so
	 * callers that only rank many actors should leave it off.
	 * @param a_jointMargin Distance in world units the joint box grows by, standing in for limb thickness.
	 * @return An empty set when the actor has no loaded 3D or no usable bound.
	 */
	[[nodiscard]] BoundPoints GetActorBoundPoints(RE::Actor& a_actor, bool a_includeSkeleton, float a_jointMargin = 0.0f);

	/**
	 * @brief True when a_eyePosition has an unobstructed line to any of the actor's eye, head, torso or feet.
	 *        The player's own collision is ignored, since a first-person ray starts inside it.
	 */
	[[nodiscard]] bool IsActorVisibleFromEye(RE::Actor& a_actor, const RE::NiPoint3& a_eyePosition);

	/**
	 * @brief Visits actors currently resolvable from the player and high-process actor list.
	 * @param a_callback Callback invoked once for each actor.
	 */
	void ForEachLoadedActor(const std::function<void(RE::Actor*)>& a_callback);
	// Stop resolving further high-process handles when the visitor returns false.
	void ForEachLoadedActorWhile(const std::function<bool(RE::Actor*)>& a_callback);

	/**
	 * @brief Visits every geometry below a scenegraph root.
	 * @param a_root Scenegraph root to traverse.
	 * @param a_callback Callback invoked for each geometry.
	 */
	void ForEachGeometry(RE::NiAVObject* a_root, const std::function<void(RE::BSGeometry*)>& a_callback);
	// Stop scenegraph traversal when the visitor returns false.
	void ForEachGeometryWhile(RE::NiAVObject* a_root, const std::function<bool(RE::BSGeometry*)>& a_callback);

	/**
	 * @brief Visits every collision object below a scenegraph root, tolerating a child count that changes or an array already null when read.
	 * @details Storage or a child freed during the walk is not protected against. Walk live actors from the
	 *          Util::MainUpdateCallSite() hook, not from Present or Reset: the engine's non-render-safe AI jobs
	 *          attach and detach actor parts while the frame is presented.
	 * @param a_root Scenegraph root to traverse; kept referenced for the duration of the walk.
	 * @param a_func Callback invoked for each collision object; return kStop to end the walk.
	 * @return The last control value returned by the callback.
	 */
	RE::BSVisit::BSVisitControl TraverseCollision(RE::NiAVObject* a_root, const std::function<RE::BSVisit::BSVisitControl(RE::bhkNiCollisionObject*)>& a_func);

	/**
	 * @brief Visits geometry in both first- and third-person actor roots.
	 * @param a_actor Actor whose loaded geometry should be traversed.
	 * @param a_callback Callback invoked for each geometry.
	 */
	void ForEachActorGeometry(RE::Actor* a_actor, const std::function<void(RE::BSGeometry*)>& a_callback);

	/**
	 * @brief Visits geometry belonging to weapons held by an actor.
	 * @param a_actor Actor whose equipped weapon geometry should be traversed.
	 * @param a_callback Callback invoked for each weapon geometry.
	 */
	void ForEachHeldWeaponGeometry(RE::Actor* a_actor, const std::function<void(RE::BSGeometry*)>& a_callback);

	/**
     * @brief Extracts the shape bounds from a collision object.
     * @param collisionObj Pointer to the collision object.
     * @param centerPos Output: center position of the shape.
     * @param radius Output: radius of the shape.
     * @return True if bounds were successfully extracted, false otherwise.
     */
	bool GetShapeBound(RE::bhkNiCollisionObject* collisionObj, RE::NiPoint3& centerPos, float& radius);

	/**
     * @brief Extracts the shape bounds from a hkpShape.
     * @param shape Pointer to the shape.
     * @param radius Output: radius of the shape.
     * @return True if bounds were successfully extracted, false otherwise.
     */
	bool ExtractShapeBound(const RE::hkpShape* shape, float& radius);

	/**
     * @brief Holds display info for an actor (used in UI tables).
     */
	struct ActorDisplayInfo
	{
		RE::TESObjectREFR* actor;  ///< Reference to the actor
		std::string name;          ///< Actor name
		std::string formID;        ///< FormID as string
		std::string type;          ///< Type string (e.g., "Actor", "Actor (Dead/Ragdoll)")
		RE::NiPoint3 pos;          ///< Position
		float sqDist;              ///< Squared distance from reference point
	};

	/**
     * @brief Gets the ragdoll center for a dead actor.
     * @param actor Pointer to the actor.
     * @param outCenter Output: center position of the ragdoll.
     * @return True if center was found, false otherwise.
     */
	inline bool GetRagdollCenter(RE::Actor* actor, RE::NiPoint3& outCenter)
	{
		if (!actor || !actor->IsDead())
			return false;
		if (auto root = actor->Get3D(false)) {
			bool found = false;
			RE::NiPoint3 ragdollCenter;
			Util::TraverseCollision(root, [&](RE::bhkNiCollisionObject* a_object) -> RE::BSVisit::BSVisitControl {
				float radius = 0.0f;
				RE::NiPoint3 centerPos;
				if (Util::GetShapeBound(a_object, centerPos, radius)) {
					ragdollCenter = centerPos;
					found = true;
					return RE::BSVisit::BSVisitControl::kStop;
				}
				return RE::BSVisit::BSVisitControl::kContinue;
			});
			if (found) {
				outCenter = ragdollCenter;
				return true;
			}
		}
		return false;
	}

	/**
     * @brief Fills outInfo with display info for an actor, including ragdoll center if dead.
     * @param ref Reference to the actor.
     * @param eyePos Position to use for distance calculation.
     * @param trackRagdolls Whether to include ragdoll info for dead actors.
     * @param outInfo Output: filled display info struct.
     * @return True if info was filled, false otherwise.
     */
	inline bool GetActorDisplayInfo(RE::TESObjectREFR* ref, const RE::NiPoint3& eyePos, bool trackRagdolls, ActorDisplayInfo& outInfo)
	{
		if (!ref)
			return false;
		auto actor = static_cast<RE::Actor*>(ref);
		outInfo.actor = ref;
		outInfo.name = ref->GetName();
		outInfo.formID = std::format("{:X}", ref->GetFormID());
		outInfo.type = "Actor";
		if (actor && actor->IsDead()) {
			if (!trackRagdolls)
				return false;
			outInfo.type = "Actor (Dead/Ragdoll)";
			RE::NiPoint3 pos;
			if (!GetRagdollCenter(actor, pos)) {
				pos = actor->GetPosition();
			}
			outInfo.pos = pos;
		} else {
			outInfo.pos = ref->GetPosition();
		}
		outInfo.sqDist = outInfo.pos.GetSquaredDistance(eyePos);
		return true;
	}
}
