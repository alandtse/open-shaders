#include "ActorCollisionProvider.h"
#include "Features/ScreenSpacePhysicalParticles/ScreenSpacePhysicalParticles.h"
#include "Utils/ActorUtils.h"
#include "Utils/CapsuleFit.h"
#include "Utils/MathUtils.h"
#include "Utils/PerfUtils.h"

#include "Features/ScreenSpacePhysicalParticles/Utils/GeometryCapture.h"
#include "Globals.h"
#include "Utils/D3D.h"
#include "Utils/VersionedRelocation.h"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstring>
#include <exception>
#include <nlohmann/json.hpp>
#include <utility>

namespace ScreenSpacePhysicalParticles
{
	namespace
	{
		constexpr float kMaximumCapsuleTeleportUnits = 128.0F;
		constexpr float kMaximumCapsuleRadiusChangeUnits = 1.0F;
		// Paint alone only has to notice new meshes and water, not every pose.
		constexpr double kPaintSampleSeconds = 1.0 / 15.0;
	}

	ActorCollisionProvider& ActorCollisionProvider::GetSingleton() noexcept
	{
		static ActorCollisionProvider singleton;
		return singleton;
	}

	void ActorCollisionProvider::SetupResources()
	{
		if (actorBuffer || !globals::d3d::device || !globals::d3d::context)
			return;

		// SM5 structured elements are limited to 2048 bytes; keep float4 records so 32-bone actors fit.
		constexpr auto records = kMaximumActors * (sizeof(ActorGPU) / sizeof(float4));
		const auto desc = StructuredBufferDesc<float4>(records, false, true);
		actorBuffer = std::make_unique<Buffer>(
			desc, nullptr, "SSPP::ActorCollision");

		D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
		srv.Format = DXGI_FORMAT_UNKNOWN;
		srv.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
		srv.Buffer.NumElements = records;
		actorBuffer->CreateSRV(srv);
	}

	void ActorCollisionProvider::MainUpdateCaptureHook::thunk()
	{
		func();
		GetSingleton().CaptureGameThreadSnapshot();
	}

	void ActorCollisionProvider::InstallGameUpdateHook()
	{
		if (hookInstalled)
			return;

		stl::write_thunk_call<MainUpdateCaptureHook>(Util::MainUpdateCallSite());
		hookInstalled = true;
		logger::debug("[SSPP] Installed game-thread actor-collision snapshot hook");
	}

	void ActorCollisionProvider::PrepareRenderFrame(bool a_required, bool a_colliding)
	{
		ApplyPendingReset();
		collisionRequired.store(a_colliding, std::memory_order_release);
		if (!a_required) {
			Snapshot discarded;
			ConsumeLatestSnapshot(discarded);
			if (samplingRequired.exchange(false, std::memory_order_acq_rel)) {
				actors.fill({});
				ActorCoatings::GetSingleton().Reset();
				count = 0;
			}
			return;
		}

		if (!samplingRequired.load(std::memory_order_acquire)) {
			samplingGeneration.fetch_add(1U, std::memory_order_acq_rel);
			samplingRequired.store(true, std::memory_order_release);
			actors.fill({});
			count = 0;
		}

		SetupResources();
		Snapshot snapshot;
		if (ConsumeLatestSnapshot(snapshot))
			UploadSnapshot(std::move(snapshot));
		else {
			bool moving = false;
			for (auto& actor : actors)
				for (auto& capsule : actor.capsules) {
					moving |= capsule.inverseDelta != 0;
					capsule.inverseDelta = 0;
					capsule.previousA = capsule.pointA;
					capsule.previousB = capsule.pointB;
				}
			if (moving)
				UploadActors();
		}
	}

	void ActorCollisionProvider::CacheSkeleton(History& entry)
	{
		entry.bones.clear();
		entry.nativeCapsules = entry.approximatedShapes = 0;
		const float unit = RE::bhkWorld::GetWorldScaleInverse();
		const auto point = [](const RE::hkVector4& v) {
			const auto values = Util::ToArray(v);
			return RE::NiPoint3{ values[0], values[1], values[2] };
		};
		Util::TraverseCollision(entry.root.get(), [&](RE::bhkNiCollisionObject* collision) {
			using Control = RE::BSVisit::BSVisitControl;
			auto* bone = collision->sceneObject;
			// Exclude attachment collision objects so replaceable equipped weapons are not cached as skeleton bones.
			if (!bone || !collision->AsBhkBlendCollisionObject() || collision->AsBhkAttachmentCollisionObject())
				return Control::kContinue;
			auto* wrapper = collision->body ? collision->body->AsBhkRigidBody() : nullptr;
			auto* body = wrapper ? wrapper->GetRigidBody() : nullptr;
			const auto* shape = body ? body->GetShape() : nullptr;
			if (!shape || bone->AsGeometry())
				return Control::kContinue;
			const auto layer = bone->GetCollisionLayer();
			if (layer != RE::COL_LAYER::kBiped && layer != RE::COL_LAYER::kBipedNoCC && layer != RE::COL_LAYER::kDeadBip)
				return Control::kContinue;
			History::BoneCapsule capsule;
			capsule.bone.reset(bone);
			if (shape->type == RE::hkpShapeType::kCapsule) {
				const auto* source = static_cast<const RE::hkpCapsuleShape*>(shape);
				capsule.a = point(source->vertexA) * unit;
				capsule.b = point(source->vertexB) * unit;
				capsule.radius = source->radius * unit;
			} else if (shape->type == RE::hkpShapeType::kSphere) {
				capsule.radius = static_cast<const RE::hkpSphereShape*>(shape)->radius * unit;
				// A sub-millimetre axis keeps the sphere's reference frame bone-relative.
				capsule.a.z = -Util::kSphereAxisHalfLength;
				capsule.b.z = Util::kSphereAxisHalfLength;
			} else {
				RE::hkTransform identity{};
				identity.rotation.col0 = RE::hkVector4{ 1, 0, 0, 0 };
				identity.rotation.col1 = RE::hkVector4{ 0, 1, 0, 0 };
				identity.rotation.col2 = RE::hkVector4{ 0, 0, 1, 0 };
				RE::hkAabb bounds;
				shape->GetAabbImpl(identity, 0, bounds);
				const auto lo = point(bounds.min) * unit, hi = point(bounds.max) * unit;
				const auto half = (hi - lo) * .5F;
				capsule.a = capsule.b = (hi + lo) * .5F;
				const float dimensions[]{ half.x, half.y, half.z };
				const auto fit = Util::FitBoxCapsule(dimensions, Util::BoxCapsuleRadius::kHypotenuseOfOtherHalves);
				capsule.radius = fit.radius;
				RE::NiPoint3 extent{};
				if (fit.axis == 0)
					extent.x = fit.reach;
				if (fit.axis == 1)
					extent.y = fit.reach;
				if (fit.axis == 2)
					extent.z = fit.reach;
				capsule.a -= extent;
				capsule.b += extent;
				++entry.approximatedShapes;
			}
			const auto axis = capsule.b - capsule.a;
			// Choose a perpendicular reference in bone space before offset so limb rotation does not twist the chart.
			capsule.reference = std::abs(axis.x) <= std::abs(axis.y) && std::abs(axis.x) <= std::abs(axis.z) ? RE::NiPoint3{ 1, 0, 0 } :
			                    std::abs(axis.y) <= std::abs(axis.z)                                         ? RE::NiPoint3{ 0, 1, 0 } :
			                                                                                                   RE::NiPoint3{ 0, 0, 1 };
			if (const auto* transformed = skyrim_cast<const RE::bhkRigidBodyT*>(wrapper)) {
				const auto q = Util::ToArray(transformed->rotation.vec);
				const RE::NiQuaternion rotation{ q[3], q[0], q[1], q[2] };
				const auto matrix = rotation.ToRotation();
				const auto translation = point(transformed->translation) * unit;
				capsule.a = matrix * capsule.a + translation;
				capsule.b = matrix * capsule.b + translation;
				capsule.reference = matrix * capsule.reference;
			}
			++entry.nativeCapsules;
			if (entry.bones.size() < kVolumesPerActor)
				entry.bones.push_back(std::move(capsule));
			return Control::kContinue;
		});
		if (entry.nativeCapsules > kVolumesPerActor)
			logger::warn("[SSPP] Actor {} has {} skeletal colliders; capacity is {}", entry.actor.identity, entry.nativeCapsules, kVolumesPerActor);
		if (!entry.bones.empty())
			return;

		struct Region
		{
			const char* a;
			const char* b;
			float radius;
		};
		static constexpr Region regions[]{
			{ "NPC Pelvis [Pelv]", "NPC Spine2 [Spn2]", 13 }, { "NPC Spine2 [Spn2]", "NPC Neck [Neck]", 17 },
			{ "NPC Head [Head]", nullptr, 10 },
			{ "NPC L UpperArm [LUar]", "NPC L Forearm [LLar]", 7 }, { "NPC L Forearm [LLar]", "NPC L Hand [LHnd]", 6 },
			{ "NPC R UpperArm [RUar]", "NPC R Forearm [RLar]", 7 }, { "NPC R Forearm [RLar]", "NPC R Hand [RHnd]", 6 },
			{ "NPC L Thigh [LThg]", "NPC L Calf [LClf]", 9 }, { "NPC L Calf [LClf]", "NPC L Foot [Lft ]", 7 },
			{ "NPC R Thigh [RThg]", "NPC R Calf [RClf]", 9 }, { "NPC R Calf [RClf]", "NPC R Foot [Rft ]", 7 }
		};
		for (unsigned i = 0; i < std::size(regions); ++i) {
			const auto& spec = regions[i];
			History::BoneCapsule capsule;
			capsule.bone.reset(entry.root->GetObjectByName(spec.a));
			capsule.endBone.reset(spec.b ? entry.root->GetObjectByName(spec.b) : capsule.bone.get());
			if (!capsule.bone || !capsule.endBone)
				continue;
			capsule.radius = spec.radius;
			capsule.reference = i < 3 ? RE::NiPoint3{ 1, 0, 0 } : RE::NiPoint3{ 0, 1, 0 };
			if (!spec.b) {
				capsule.a.z = -4;
				capsule.b.z = 4;
			}
			entry.bones.push_back(std::move(capsule));
		}
		for (const char* name : { "NPC L Foot [Lft ]", "NPC R Foot [Rft ]" }) {
			History::BoneCapsule capsule;
			capsule.bone.reset(entry.root->GetObjectByName(name));
			if (!capsule.bone)
				continue;
			capsule.a.y = -4;
			capsule.b.y = 8;
			capsule.radius = 8;
			capsule.reference = { 0, 0, 1 };
			entry.bones.push_back(std::move(capsule));
		}
	}

	void ActorCollisionProvider::CaptureGameThreadSnapshot()
	{
		std::lock_guard<std::mutex> lock(inspectionMutex);
		if (!samplingRequired.load(std::memory_order_acquire) || !globals::features::screenSpacePhysicalParticles.IsEnabled()) {
			history = {};
			residentHandles = {};
			return;
		}
		const double started = Util::GetNowSecs();
		const auto generation = samplingGeneration.load(std::memory_order_acquire);
		const bool colliding = collisionRequired.load(std::memory_order_acquire);
		if (!colliding && historyGeneration == generation && started - lastSampleSeconds < kPaintSampleSeconds) {
			sampleSkipped = true;
			return;
		}
		lastSampleSeconds = started;
		Snapshot snapshot;
		snapshot.generation = generation;
		snapshot.sequence = ++nextSequence;
		if (historyGeneration != snapshot.generation) {
			history = {};
			residentHandles = {};
			historyGeneration = snapshot.generation;
		}
		auto* ui = globals::game::ui;
		if (!ui || !globals::game::deltaTime)
			return;
		auto* player = globals::game::player;
		// The last sample is several frames old after a skip, so it cannot give a velocity.
		const float dt = std::exchange(sampleSkipped, false) || ui->GameIsPaused() ? 0.0F : *globals::game::deltaTime;
		const auto limits = selectionLimits.load(std::memory_order_acquire);
		const auto residentLimit = std::clamp(limits.residentActors, 1, static_cast<int>(kResidentActors));
		const auto limit = std::clamp(limits.collidingActors, 1, std::min(residentLimit, static_cast<int>(kMaximumActors)));
		std::array<RE::NiPointer<RE::Actor>, kResidentActors> retained{};
		const auto eligible = [&](RE::Actor* actor, float radius) {
			return actor && actor->Get3D(false) && !actor->IsDisabled() && !actor->IsMarkedForDeletion() && player &&
			       (actor == player || (actor->GetPosition() - player->GetPosition()).SqrLength() <= radius * radius);
		};
		if (player)
			retained[0].reset(player);
		for (int i = 1; i < residentLimit; ++i) {
			auto actor = residentHandles[i].get();
			if (eligible(actor.get(), limits.residentRadius))
				retained[i] = actor;
		}
		const auto emptyResident = [&]() { return std::find_if(retained.begin() + 1, retained.begin() + residentLimit, [](const auto& actor) { return !actor; }); };
		if (emptyResident() != retained.begin() + residentLimit)
			Util::ForEachLoadedActorWhile([&](RE::Actor* actor) {
				if (eligible(actor, limits.residentRadius) && std::ranges::none_of(retained, [&](const auto& p) { return p.get() == actor; }))
					emptyResident()->reset(actor);
				return emptyResident() != retained.begin() + residentLimit;
			});
		residentHandles = {};
		for (int i = 0; i < residentLimit; ++i)
			if (retained[i]) {
				residentHandles[i] = retained[i]->GetHandle();
				snapshot.residents.push_back({ residentHandles[i].native_handle(), RE::NiPointer<RE::NiAVObject>(retained[i]->Get3D(false)), Core::kInvalidRoute, retained[i]->GetFormID() });
			}
		std::array<RE::Actor*, kMaximumActors> selected{};
		selected[0] = player;
		const float collisionRadius = std::min(limits.collisionRadius, limits.residentRadius);
		for (int i = 1; i < limit; ++i) {
			auto actor = history[i].handle.get();
			if (eligible(actor.get(), collisionRadius) && std::ranges::any_of(retained, [&](const auto& p) { return p == actor; }))
				selected[i] = actor.get();
		}
		for (const auto& actor : retained) {
			auto empty = std::find(selected.begin() + 1, selected.begin() + limit, nullptr);
			if (empty == selected.begin() + limit)
				break;
			if (eligible(actor.get(), collisionRadius) && std::ranges::find(selected, actor.get()) == selected.end())
				*empty = actor.get();
		}
		for (auto& resident : snapshot.residents)
			for (UINT i = 0; i < selected.size(); ++i)
				if (selected[i] && selected[i]->GetHandle().native_handle() == resident.actor)
					resident.collisionIndex = i;
		std::array<History, kMaximumActors> nextHistory{};
		for (std::uint32_t i = 0; i < kMaximumActors; ++i) {
			auto* actor = selected[i];
			if (!actor)
				continue;
			auto* root = actor->Get3D(false);
			if (!root)
				continue;
			ActorGPU output{};
			const auto handle = actor->GetHandle();
			output.identity = handle.native_handle();
			History* previous = nullptr;
			for (auto& entry : history) {
				if (entry.handle == handle && entry.root.get() == root) {
					previous = &entry;
					break;
				}
			}
			auto& next = nextHistory[i];
			next.handle = handle;
			next.root.reset(root);
			if (previous) {
				next.bones = std::move(previous->bones);
				next.skeleton = previous->skeleton;
				next.referenceMeshes = std::move(previous->referenceMeshes);
				next.nativeCapsules = previous->nativeCapsules;
				next.approximatedShapes = previous->approximatedShapes;
			} else {
				next.actor.identity = output.identity;
				CacheSkeleton(next);
				std::string key;
				for (const auto& bone : next.bones) {
					key.append(bone.bone->name.c_str()).push_back('\0');
					key.append(bone.endBone ? bone.endBone->name.c_str() : "").push_back('\0');
					for (const auto& p : { bone.a, bone.b, bone.reference })
						key.append(reinterpret_cast<const char*>(&p), sizeof(p));
					key.append(reinterpret_cast<const char*>(&bone.radius), sizeof(bone.radius));
				}
				if (key.empty())
					key = std::to_string(output.identity);
				next.skeleton = std::make_shared<const std::string>(std::move(key));
			}
			if (ActorCoatings::GetSingleton().Needed()) {
				const auto first = snapshot.surfaces.size();
				ActorCoatings::Gather(actor, snapshot.surfaces);
				PrepareReferencePoses(next, std::span(snapshot.surfaces).subspan(first));
				for (auto j = first; j < snapshot.surfaces.size(); ++j) {
					snapshot.surfaces[j].actorIndex = i;
					snapshot.surfaces[j].skeleton = next.skeleton;
				}
			}
			const auto append = [&](unsigned index, RE::NiPoint3 a, RE::NiPoint3 b, float radius, RE::NiPoint3 reference) {
				if (!Util::IsFinite(a) || !Util::IsFinite(b) || !std::isfinite(radius) || radius <= 0 || radius > 8192)
					return;
				auto& capsule = output.capsules[index];
				capsule.pointA = Util::ToFloat3(a);
				capsule.pointB = Util::ToFloat3(b);
				capsule.radius = radius;
				capsule.forwardX = std::sin(actor->GetAngleZ());
				capsule.forwardY = std::cos(actor->GetAngleZ());
				capsule.frameReference = float4{ reference.x, reference.y, reference.z, 1 };
				capsule.previousA = capsule.pointA;
				capsule.previousB = capsule.pointB;
				if (previous && index < previous->actor.capsuleCount && dt > 0 && dt <= 0.1F) {
					const auto& old = previous->actor.capsules[index];
					const RE::NiPoint3 pa{ old.pointA.x, old.pointA.y, old.pointA.z }, pb{ old.pointB.x, old.pointB.y, old.pointB.z };
					if ((a - pa).SqrLength() < kMaximumCapsuleTeleportUnits * kMaximumCapsuleTeleportUnits &&
						(b - pb).SqrLength() < kMaximumCapsuleTeleportUnits * kMaximumCapsuleTeleportUnits && std::abs(old.radius - radius) < kMaximumCapsuleRadiusChangeUnits) {
						capsule.previousA = old.pointA;
						capsule.previousB = old.pointB;
						capsule.inverseDelta = 1.0F / dt;
					}
				}
				const auto expand = [&](float3 p) {
					output.minimum.x = std::min(output.minimum.x, p.x - radius);
					output.maximum.x = std::max(output.maximum.x, p.x + radius);
					output.minimum.y = std::min(output.minimum.y, p.y - radius);
					output.maximum.y = std::max(output.maximum.y, p.y + radius);
					output.minimum.z = std::min(output.minimum.z, p.z - radius);
					output.maximum.z = std::max(output.maximum.z, p.z + radius);
				};
				expand(capsule.pointA);
				expand(capsule.pointB);
				expand(capsule.previousA);
				expand(capsule.previousB);
			};
			output.minimum = float3{ FLT_MAX, FLT_MAX, FLT_MAX };
			output.maximum = float3{ -FLT_MAX, -FLT_MAX, -FLT_MAX };
			output.capsuleCount = static_cast<std::uint32_t>(next.bones.size());
			for (unsigned capsule = 0; capsule < next.bones.size(); ++capsule) {
				const auto& source = next.bones[capsule];
				const auto& transform = source.bone->world;
				const auto& endTransform = source.endBone ? source.endBone->world : transform;
				append(capsule, transform * source.a, endTransform * source.b,
					source.radius * std::abs(transform.scale), transform.rotate * source.reference);
			}
			if (next.bones.empty()) {
				const auto lo = actor->GetBoundMin(), hi = actor->GetBoundMax();
				const float scale = std::abs(actor->GetBaseHeight());
				RE::NiMatrix3 rotation;
				rotation.MakeZRotation(actor->GetAngleZ());
				const auto center = actor->GetPosition() + rotation * ((lo + hi) * (.5F * scale));
				const float radius = .5F * std::max(std::abs(hi.x - lo.x), std::abs(hi.y - lo.y)) * scale;
				const float segment = std::max(.5F * std::abs(hi.z - lo.z) * scale - radius, 0.0F);
				append(0, center - RE::NiPoint3{ 0, 0, segment }, center + RE::NiPoint3{ 0, 0, segment }, radius,
					rotation * RE::NiPoint3{ 1, 0, 0 });
				output.capsuleCount = 1;
			}
			if (output.maximum.x < output.minimum.x)
				continue;
			const auto n = i;
			snapshot.count = i + 1;
			snapshot.actors[n] = output;
			next.actor = output;
		}

		history = std::move(nextHistory);
		preparationMs = (Util::GetNowSecs() - started) * 1000.0;
		preparationSamples[preparationSampleIndex++ % preparationSamples.size()] = preparationMs;
		preparationSampleCount = std::min(preparationSampleCount + 1, static_cast<std::uint32_t>(preparationSamples.size()));
		if (!samplingRequired.load(std::memory_order_acquire) || snapshot.generation != samplingGeneration.load(std::memory_order_acquire))
			return;
		PublishGameThreadSnapshot(std::move(snapshot));
	}

	nlohmann::json ActorCollisionProvider::Inspect() const
	{
		InspectionData data;
		{
			std::lock_guard<std::mutex> lock(inspectionMutex);
			data.history = history;
			data.preparationMs = preparationMs;
			data.preparationSamples = preparationSamples;
			data.preparationSampleCount = preparationSampleCount;
		}
		auto actorRows = nlohmann::json::array();
		for (const auto& old : data.history) {
			auto actor = old.handle.get();
			if (!actor || !old.root || actor->Get3D(false) != old.root.get())
				continue;
			auto meshes = nlohmann::json::array();
			const auto visit = [&](RE::BSGeometry* geometry) {
				const auto& data = geometry->GetGeometryRuntimeData();
				const auto* skin = data.skinInstance.get();
				auto partitions = nlohmann::json::array();
				if (skin && skin->skinPartition)
					for (std::uint32_t i = 0; i < skin->skinPartition->numPartitions; ++i) {
						const auto& part = skin->skinPartition->partitions[i];
						partitions.push_back({ { "bones", part.numBones }, { "triangles", part.triangles },
							{ "buffers", part.buffData && part.buffData->vertexBuffer && part.buffData->indexBuffer },
							{ "palette", part.bones != nullptr } });
					}
				meshes.push_back({ { "name", geometry->name.c_str() }, { "type", static_cast<unsigned>(geometry->GetType().get()) },
					{ "shaderFlags", data.shaderProperty ? data.shaderProperty->flags.underlying() : 0 }, { "materialFeature", data.shaderProperty && data.shaderProperty->material ? static_cast<int>(data.shaderProperty->material->GetFeature()) : -1 },
					{ "skin", skin != nullptr }, { "boneTransforms", skin && skin->boneWorldTransforms },
					{ "skinData", skin && skin->skinData }, { "matrices", skin ? skin->numMatrices : 0 },
					{ "uv", data.vertexDesc.HasFlag(RE::BSGraphics::Vertex::VF_UV) }, { "partitions", partitions } });
				if (const auto ref = std::ranges::find_if(old.referenceMeshes, [&](const auto& mesh) { return mesh.geometry.get() == geometry; }); ref != old.referenceMeshes.end()) {
					auto caps = nlohmann::json::array();
					for (UINT i = 0; i < ref->reference->actor.capsuleCount; ++i) {
						const auto& c = ref->reference->actor.capsules[i];
						if (c.radius > 0)
							caps.push_back({ { "index", i }, { "a", { c.pointA.x, c.pointA.y, c.pointA.z } }, { "b", { c.pointB.x, c.pointB.y, c.pointB.z } }, { "radius", c.radius } });
					}
					meshes.back()["referenceCapsules"] = std::move(caps);
				}
				return RE::BSVisit::BSVisitControl::kContinue;
			};
			Utils::TraverseCaptureGeometries(old.root.get(), visit);
			auto capsuleRows = nlohmann::json::array();
			for (std::uint32_t i = 0; i < old.actor.capsuleCount; ++i) {
				const auto& capsule = old.actor.capsules[i];
				const auto* bone = i < old.bones.size() ? old.bones[i].bone.get() : nullptr;
				capsuleRows.push_back({ { "a", { capsule.pointA.x, capsule.pointA.y, capsule.pointA.z } }, { "b", { capsule.pointB.x, capsule.pointB.y, capsule.pointB.z } }, { "radius", capsule.radius }, { "inverseDelta", capsule.inverseDelta },
					{ "bone", bone ? bone->name.c_str() : "" }, { "collisionType", bone && bone->collisionObject ? bone->collisionObject->GetRTTI()->GetName() : "" } });
			}
			actorRows.push_back({ { "handle", old.actor.identity }, { "formID", actor->GetFormID() }, { "slot", &old - data.history.data() }, { "name", actor->GetName() }, { "nativeColliders", old.nativeCapsules }, { "approximatedShapes", old.approximatedShapes }, { "droppedColliders", old.nativeCapsules > kVolumesPerActor ? old.nativeCapsules - kVolumesPerActor : 0 }, { "capsuleCount", old.actor.capsuleCount }, { "capsuleSource", old.nativeCapsules ? "skeleton" : old.bones.empty() ? "bounds-fallback" :
																																																																																																																										 "humanoid-fallback" },
				{ "capsules", capsuleRows }, { "meshes", meshes } });
		}
		std::vector<double> timings(data.preparationSamples.begin(), data.preparationSamples.begin() + data.preparationSampleCount);
		std::ranges::sort(timings);
		double total = 0;
		for (double value : timings) total += value;
		return { { "preparationMs", data.preparationMs }, { "preparation", { { "samples", timings.size() }, { "avgMs", timings.empty() ? 0 : total / timings.size() }, { "p95Ms", Util::Percentile<double>(timings, .95) }, { "p99Ms", Util::Percentile<double>(timings, .99) } } }, { "actors", actorRows } };
	}

	void ActorCollisionProvider::PublishGameThreadSnapshot(Snapshot&& a_snapshot) noexcept
	{
		for (auto& slot : snapshotSlots) {
			auto expected = SlotState::kEmpty;
			if (!slot.state.compare_exchange_strong(
					expected, SlotState::kWriting, std::memory_order_acq_rel)) {
				continue;
			}
			slot.snapshot = std::move(a_snapshot);
			slot.state.store(SlotState::kReady, std::memory_order_release);
			return;
		}
	}

	bool ActorCollisionProvider::ConsumeLatestSnapshot(Snapshot& a_snapshot) noexcept
	{
		const auto expectedGeneration = samplingGeneration.load(std::memory_order_acquire);
		bool found{};
		for (auto& slot : snapshotSlots) {
			auto expected = SlotState::kReady;
			if (!slot.state.compare_exchange_strong(
					expected, SlotState::kReading, std::memory_order_acq_rel)) {
				continue;
			}

			if (slot.snapshot.generation == expectedGeneration &&
				(!found || slot.snapshot.sequence > a_snapshot.sequence)) {
				a_snapshot = std::move(slot.snapshot);
				found = true;
			}
			slot.snapshot = {};
			slot.state.store(SlotState::kEmpty, std::memory_order_release);
		}
		return found;
	}

	void ActorCollisionProvider::UploadSnapshot(Snapshot&& a_snapshot)
	{
		actors = a_snapshot.actors;
		count = std::min(a_snapshot.count, kMaximumActors);
		ActorCoatings::GetSingleton().Submit(std::move(a_snapshot.surfaces), std::move(a_snapshot.residents));

		UploadActors();
	}

	void ActorCollisionProvider::UploadActors()
	{
		if (actorBuffer) {
			D3D11_MAPPED_SUBRESOURCE mapped{};
			DX::ThrowIfFailed(globals::d3d::context->Map(
				actorBuffer->resource.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped));
			std::memcpy(mapped.pData, actors.data(), sizeof(actors));
			globals::d3d::context->Unmap(actorBuffer->resource.get(), 0);
		}
	}

	void ActorCollisionProvider::Reset() noexcept
	{
		samplingRequired.store(false, std::memory_order_release);
		samplingGeneration.fetch_add(1U, std::memory_order_acq_rel);
		resetPending.store(true, std::memory_order_release);
	}

	void ActorCollisionProvider::ApplyPendingReset() noexcept
	{
		if (!resetPending.exchange(false, std::memory_order_acq_rel))
			return;
		for (auto& slot : snapshotSlots) {
			auto expected = SlotState::kReady;
			if (slot.state.compare_exchange_strong(expected, SlotState::kReading, std::memory_order_acq_rel)) {
				slot.snapshot = {};
				slot.state.store(SlotState::kEmpty, std::memory_order_release);
			}
		}
		actors.fill({});
		count = 0;
		try {
			ActorCoatings::GetSingleton().Reset();
		} catch (const std::exception& error) {
			logger::error("[SSPP] Coating reset failed: {}", error.what());
		}
	}
}
