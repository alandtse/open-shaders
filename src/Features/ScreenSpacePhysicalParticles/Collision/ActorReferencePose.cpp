#include "ActorBindPose.h"
#include "ActorCollisionProvider.h"
#include "Utils/ActorUtils.h"
#include "Utils/MathUtils.h"
#include <RE/H/hkaSkeleton.h>
#include <RE/H/hkbCharacterSetup.h>
#include <algorithm>
#include <cmath>
#include <unordered_map>

namespace ScreenSpacePhysicalParticles
{
	void ActorCollisionProvider::PrepareReferencePoses(History& entry, std::span<ActorCoatings::Pose> poses)
	{
		bool rebuild = entry.referenceMeshes.size() != poses.size();
		for (size_t i = 0; !rebuild && i < poses.size(); ++i) {
			const auto& old = entry.referenceMeshes[i];
			const auto& pose = poses[i];
			rebuild = old.geometry != pose.geometry || old.skin != pose.skin || old.data.get() != (pose.skin ? pose.skin->skinData.get() : nullptr);
		}
		if (rebuild) {
			struct Binding
			{
				const RE::NiAVObject* root{};
				RE::NiTransform toRoot;
			};
			std::unordered_map<const RE::NiAVObject*, Binding> bindings;
			const auto valid = [](const RE::NiTransform& t) {
				if (!std::isfinite(t.scale) || std::abs(t.scale) < Util::kZeroScaleEpsilon)
					return false;
				for (const auto& row : t.rotate.entry)
					for (float v : row)
						if (!std::isfinite(v))
							return false;
				return Util::IsFinite(t.translate);
			};
			// NiSkinData stores mesh -> bone and root-parent -> mesh bind transforms; never infer from animated matrices.
			for (const auto& pose : poses) {
				const auto* skin = pose.skin.get();
				auto* data = skin ? skin->skinData.get() : nullptr;
				if (!data || !skin->bones || !valid(data->rootParentToSkin))
					continue;
				const auto meshToRoot = data->rootParentToSkin.Invert();
				for (UINT i = 0; i < data->GetBoneCount(); ++i) {
					const auto& toBone = data->GetBoneDataSkinToBone(i);
					if (skin->bones[i] && valid(toBone))
						bindings.try_emplace(skin->bones[i], Binding{ skin->rootParent, meshToRoot * toBone.Invert() });
				}
			}
			const bool missingBones = std::ranges::any_of(entry.bones, [&](const auto& bone) {
				return !bindings.contains(bone.bone.get()) || (bone.endBone && !bindings.contains(bone.endBone.get()));
			});
			bool skeletonReady = !missingBones;
			RE::BSTSmartPointer<RE::BSAnimationGraphManager> manager;
			if (auto actor = entry.handle.get(); missingBones && actor && actor->GetAnimationGraphManager(manager) && manager) {
				RE::BSSpinLockGuard lock(manager->GetRuntimeData().updateLock);
				for (const auto& graph : manager->graphs) {
					// Do not borrow the player's first-person skeleton for body coating.
					RE::NiAVObject* graphRoot = graph ? graph->rootNode : nullptr;
					while (graphRoot && graphRoot != entry.root.get()) graphRoot = graphRoot->parent;
					if (!graphRoot)
						continue;
					const auto* setup = graph ? graph->characterInstance.setup.get() : nullptr;
					const auto* skeleton = setup ? setup->animationSkeleton.get() : nullptr;
					if (!skeleton || skeleton->bones.size() != skeleton->referencePose.size() ||
						skeleton->bones.size() != skeleton->parentIndices.size())
						continue;
					skeletonReady = true;
					const auto boneCount = static_cast<size_t>(skeleton->bones.size());
					std::vector<RE::NiAVObject*> nodes(boneCount);
					std::vector<RE::NiTransform> local(boneCount);
					std::vector<std::optional<RE::NiTransform>> bind(boneCount);
					const RE::NiAVObject* root = nullptr;
					bool validPose = true;
					for (size_t i = 0; i < boneCount; ++i) {
						const auto& ref = skeleton->referencePose[static_cast<int>(i)];
						const auto q = Util::ToArray(ref.rotation.vec);
						const auto p = Util::ToArray(ref.translation);
						const auto s = Util::ToArray(ref.scale);
						local[i].rotate = RE::NiQuaternion{ q[3], q[0], q[1], q[2] }.ToRotation();
						// Animation reference translations use engine units, unlike rigid bodies.
						local[i].translate = { p[0], p[1], p[2] };
						local[i].scale = s[0];
						const auto parent = skeleton->parentIndices[static_cast<int>(i)];
						validPose &= valid(local[i]) && std::abs(s[0] - s[1]) < Util::kUniformScaleEpsilon && std::abs(s[0] - s[2]) < Util::kUniformScaleEpsilon && parent < static_cast<int>(i);
						const char* name = skeleton->bones[static_cast<int>(i)].name.c_str();
						nodes[i] = name ? entry.root->GetObjectByName(name) : nullptr;
						if (const auto found = bindings.find(nodes[i]); found != bindings.end()) {
							if (!root)
								root = found->second.root;
							if (root == found->second.root)
								bind[i] = found->second.toRoot;
						}
					}
					if (!validPose || !root)
						continue;
					CompleteActorBindPose({ skeleton->parentIndices.data(), boneCount }, local, bind);
					for (size_t i = 0; i < boneCount; ++i)
						if (nodes[i] && bind[i])
							bindings.try_emplace(nodes[i], Binding{ root, *bind[i] });
				}
			}
			if (!skeletonReady)
				return;
			entry.referenceMeshes.clear();
			for (auto& pose : poses) {
				const auto* skin = pose.skin.get();
				auto* data = skin ? skin->skinData.get() : nullptr;
				std::unordered_map<const RE::NiAVObject*, RE::NiTransform> boneToMesh;
				RE::NiTransform meshToRoot;
				const RE::NiAVObject* root = nullptr;
				bool meshValid = false;
				if (data && skin->bones && valid(data->rootParentToSkin)) {
					meshToRoot = data->rootParentToSkin.Invert();
					root = skin->rootParent;
					meshValid = true;
					for (UINT i = 0; i < data->GetBoneCount(); ++i) {
						const auto& toBone = data->GetBoneDataSkinToBone(i);
						if (skin->bones[i] && valid(toBone))
							boneToMesh.emplace(skin->bones[i], toBone.Invert());
					}
				} else if (!skin) {
					RE::NiTransform attachment;
					for (RE::NiAVObject* node = pose.geometry.get(); node;) {
						if (auto found = bindings.find(node); found != bindings.end()) {
							meshToRoot = found->second.toRoot * attachment;
							root = found->second.root;
							meshValid = true;
							break;
						}
						attachment = node->local * attachment;
						node = node->parent;
					}
				}
				if (meshValid) {
					const auto rootToMesh = meshToRoot.Invert();
					for (const auto& [bone, binding] : bindings)
						if (binding.root == root)
							boneToMesh.try_emplace(bone, rootToMesh * binding.toRoot);
				}
				auto reference = std::make_shared<ActorReferencePose>();
				reference->actor.capsuleCount = static_cast<UINT>(entry.bones.size());
				std::string key;
				for (UINT i = 0; meshValid && i < entry.bones.size(); ++i) {
					auto source = entry.bones[i];
					const auto bone = boneToMesh.find(source.bone.get());
					const auto end = boneToMesh.find(source.endBone ? source.endBone.get() : source.bone.get());
					if (bone == boneToMesh.end() || end == boneToMesh.end())
						continue;
					if (source.endBone) {
						source.b = bone->second.Invert() * (end->second * source.b);
						source.endBone = nullptr;
					}
					const auto a = bone->second * source.a, b = bone->second * source.b;
					const auto axis = bone->second.rotate * source.reference;
					auto& c = reference->actor.capsules[i];
					c.pointA = c.previousA = Util::ToFloat3(a);
					c.pointB = c.previousB = Util::ToFloat3(b);
					c.radius = source.radius * std::abs(bone->second.scale);
					c.frameReference = float4{ axis.x, axis.y, axis.z, 1 };
				}
				key.append(reinterpret_cast<const char*>(&reference->actor), sizeof(reference->actor));
				reference->key = std::make_shared<const std::string>(std::move(key));
				entry.referenceMeshes.push_back({ pose.geometry, pose.skin, skin ? skin->skinData : nullptr, reference });
			}
		}
		for (size_t i = 0; i < poses.size(); ++i) poses[i].reference = entry.referenceMeshes[i].reference;
	}
}
