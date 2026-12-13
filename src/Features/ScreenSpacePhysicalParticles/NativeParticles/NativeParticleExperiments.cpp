#include "NativeParticles.h"
#include "Utils/MathUtils.h"

#ifdef DEVBENCH_BRIDGE_ENABLED
#	include <RE/B/BGSImpactManager.h>
#	include <RE/B/BSTempEffectParticle.h>
#	include <RE/N/NiControllerManager.h>
#	include <RE/N/NiControllerSequence.h>
#	include <RE/N/NiPSysData.h>
#	include <RE/N/NiPSysModifier.h>
#	include <SKSE/Impl/Util.h>

namespace ScreenSpacePhysicalParticles
{
	const char* NativeParticles::ExperimentSchema()
	{
		return R"({"description":"Session-only native-particle diagnostics and test effects. status reports admission, optional hook timings and asynchronous GPU counts; details includes materials, native particle samples and lifetime ranges. controls changes admission, lifetime multiplier or diagnostics; inboxLimit reduces the CPU queue for pressure tests (normal capacity 16384). spawn creates meshes-relative NIFs, capped at 16 per request and 64 active effects. duration extends loaded effects up to 180 seconds. move translates selected effects; stopEmission stops their NiPSysEmitterCtlr controllers. play starts controllers of the latest spawn or its named sequence. clear detaches test effects and reports unfinished cleanup. impacts lists matching impact sets; impact invokes the player's impact ray. Never writes settings or saves.",
		"inputSchema":{"type":"object","properties":{
			"action":{"type":"string","enum":["status","controls","spawn","play","stopEmission","duration","move","clear","impacts","impact"]},
			"delta":{"type":"array","items":{"type":"number","minimum":-512,"maximum":512},"minItems":3,"maxItems":3},
			"allTestEffects":{"type":"boolean","description":"Report or extend every active test effect instead of the latest spawn."},
			"remainingSeconds":{"type":"number","minimum":0.1,"maximum":180},
			"lifetimeMultiplier":{"type":"number","minimum":0.1,"maximum":10},
			"details":{"type":"boolean"},"enabled":{"type":"boolean"},"verbose":{"type":"boolean"},
			"debugQuads":{"type":"boolean"},"measureHook":{"type":"boolean"},
			"inboxLimit":{"type":"integer","minimum":1,"maximum":16384},
			"resetMeasurements":{"type":"boolean"},"model":{"type":"string"},"sequence":{"type":"string"},
			"count":{"type":"integer","minimum":1,"maximum":16},"flags":{"type":"integer","minimum":0,"maximum":7},
			"lifetime":{"type":"number","minimum":0.1,"maximum":30},"scale":{"type":"number","minimum":0.01,"maximum":10},
			"position":{"type":"array","items":{"type":"number"},"minItems":3,"maxItems":3},
			"rotationDegrees":{"type":"array","items":{"type":"number"},"minItems":3,"maxItems":3,"description":"Spawn Euler XYZ rotation in degrees; default identity. Local +Z is the blood spray axis."},
			"filter":{"type":"string"},"formID":{"type":"integer"},"node":{"type":"string"},
			"length":{"type":"number","minimum":1,"maximum":4096},
			"direction":{"type":"array","items":{"type":"number"},"minItems":3,"maxItems":3}
		}}})";
	}

	namespace
	{
		json CollectImpactDataSets(const json& request)
		{
			json matches = json::array();
			const auto filter = request.value("filter", std::string("metal"));
			if (auto* data = RE::TESDataHandler::GetSingleton())
				for (auto* set : data->GetFormArray<RE::BGSImpactDataSet>()) {
					if (!set)
						continue;
					json models = json::array();
					for (const auto& [material, impact] : set->impactMap) {
						const auto* path = impact ? impact->GetModel() : nullptr;
						if (path && SKSE::stl::string::icontains(path, filter))
							models.push_back({ { "model", path }, { "impactFormID", impact->GetFormID() },
								{ "material", material && material->materialName.c_str() ? material->materialName.c_str() : "" } });
					}
					if (!models.empty())
						matches.push_back({ { "formID", set->GetFormID() }, { "models", models } });
					if (matches.size() == 64)
						break;
				}
			return { { "impactDataSets", matches } };
		}

		json PlayPlayerImpact(const json& request)
		{
			auto* player = globals::game::player;
			auto* set = RE::TESForm::LookupByID<RE::BGSImpactDataSet>(request.at("formID").get<std::uint32_t>());
			auto* manager = RE::BGSImpactManager::GetSingleton();
			if (!player || !player->Is3DLoaded() || !set || !manager)
				return { { "error", "loaded player and impact data set required" } };
			const auto values = request.value("direction", std::array<float, 3>{ 0, 0, -1 });
			RE::NiPoint3 direction{ values[0], values[1], values[2] };
			const float length = std::clamp(request.value("length", 500.0F), 1.0F, 4096.0F);
			if (!std::isfinite(direction.x) || !std::isfinite(direction.y) || !std::isfinite(direction.z) ||
				!std::isfinite(length) || direction.SqrLength() < Util::kZeroVectorEpsilon)
				return { { "error", "invalid impact ray" } };
			direction.Unitize();
			const auto node = request.value("node", std::string("NPC Head [Head]"));
			return { { "played", manager->PlayImpactEffect(player, set, node.c_str(), direction, length, false, false) } };
		}
	}

	struct NativeParticles::ExperimentState
	{
		std::vector<RE::NiPointer<RE::BSTempEffectParticle>> effects;
		// AE10700 constructs 512 alpha groups without bounds checks in AE107670; cap total active test effects.
		std::vector<RE::NiPointer<RE::BSTempEffectParticle>> activeEffects;
		std::vector<RE::NiPointer<RE::BSTempEffectParticle>> retiringEffects;
	};

	void NativeParticles::DrainRetiringEffects(ExperimentState& state)
	{
		for (const auto& effect : state.retiringEffects) {
			effect->lifetime = 0;
			if (effect->particleObject && effect->particleObject->parent)
				effect->Detach();
		}
		std::erase_if(state.retiringEffects, [](const auto& effect) {
			return !effect->cloneTask && (!effect->particleObject || !effect->particleObject->parent);
		});
	}

	json NativeParticles::Experiment(const json& request)
	{
		static ExperimentState state;
		// Detach may clear initialized without advancing age; release old-save handles explicitly on reset.
		if (experimentsReset.exchange(false, std::memory_order_acquire)) {
			state.effects.clear();
			state.activeEffects.clear();
			state.retiringEffects.clear();
		}
		DrainRetiringEffects(state);
		std::erase_if(state.activeEffects, [](const auto& effect) {
			return effect->age >= effect->lifetime ||
			       (effect->initialized && (!effect->particleObject || !effect->particleObject->parent));
		});
		const auto action = request.value("action", std::string("status"));
		if (action == "clear")
			return ExperimentClear(state);
		if (action == "duration")
			return ExperimentDuration(state, request);
		if (action == "move")
			return ExperimentMove(state, request);
		if (action == "impacts")
			return CollectImpactDataSets(request);
		if (action == "impact")
			return PlayPlayerImpact(request);
		if (action == "stopEmission")
			return ExperimentStopEmission(state, request);
		if (action == "play")
			return ExperimentPlay(state, request);
		if (action == "controls")
			ExperimentControls(request);
		else if (action == "spawn")
			return ExperimentSpawn(state, request);
		else if (action != "status")
			return { { "error", "unknown action" } };
		return ExperimentStatus(state, request);
	}

	json NativeParticles::ExperimentClear(ExperimentState& state)
	{
		const auto count = state.activeEffects.size();
		state.retiringEffects.insert(state.retiringEffects.end(), state.activeEffects.begin(), state.activeEffects.end());
		state.effects.clear();
		state.activeEffects.clear();
		DrainRetiringEffects(state);
		return { { "cleared", count }, { "pendingCleanup", state.retiringEffects.size() }, { "activeTestEffects", 0 } };
	}

	json NativeParticles::ExperimentDuration(ExperimentState& state, const json& request)
	{
		const auto& selected = request.value("allTestEffects", false) ? state.activeEffects : state.effects;
		const float remaining = request.at("remainingSeconds").get<float>();
		if (!std::isfinite(remaining) || remaining < 0.1F || remaining > 180)
			return { { "error", "remainingSeconds must be within 0.1..180" } };
		for (const auto& effect : selected)
			if (!effect->particleObject || !effect->particleObject->parent || !std::isfinite(effect->age))
				return { { "error", "all selected test effects must be loaded and attached" } };
		json changed = json::array();
		for (const auto& effect : selected) {
			effect->lifetime = std::max(effect->age, 0.0F) + remaining;
			changed.push_back({ { "effectID", effect->effectID }, { "age", effect->age }, { "lifetime", effect->lifetime } });
		}
		return { { "updated", changed.size() }, { "effects", changed } };
	}

	json NativeParticles::ExperimentMove(ExperimentState& state, const json& request)
	{
		const auto& selected = request.value("allTestEffects", false) ? state.activeEffects : state.effects;
		if (selected.empty())
			return { { "error", "spawn test effects first" } };
		const auto values = request.at("delta").get<std::array<float, 3>>();
		if (std::ranges::any_of(values, [](float value) { return !std::isfinite(value) || std::abs(value) > 512; }))
			return { { "error", "move delta components must be within -512..512" } };
		for (const auto& effect : selected)
			if (!effect->particleObject || !effect->particleObject->parent ||
				!std::isfinite(effect->particleObject->parent->world.scale) || std::abs(effect->particleObject->parent->world.scale) < Util::kZeroVectorEpsilon)
				return { { "error", "test effects must be attached with valid parent scale" } };
		const RE::NiPoint3 delta{ values[0], values[1], values[2] };
		for (const auto& effect : selected) {
			auto& root = *effect->particleObject;
			const auto& parent = root.parent->world;
			root.local.translate += (parent.rotate.Transpose() * delta) / parent.scale;
			effect->particleEffectTransform.translate += delta;
		}
		return { { "moved", selected.size() }, { "delta", values }, { "queued", true } };
	}

	json NativeParticles::ExperimentStopEmission(ExperimentState& state, const json& request)
	{
		unsigned stopped = 0;
		const auto& selected = request.value("allTestEffects", false) ? state.activeEffects : state.effects;
		for (const auto& effect : selected)
			if (effect->particleObject)
				RE::BSVisit::TraverseScenegraphObjects(effect->particleObject.get(), [&](RE::NiAVObject* object) {
					for (auto* controller = object->GetControllers(); controller; controller = controller->GetNext())
						if (std::string_view(controller->GetRTTI()->GetName()) == "NiPSysEmitterCtlr") {
							controller->Stop();
							++stopped;
						}
					return RE::BSVisit::BSVisitControl::kContinue;
				});
		return { { "stoppedEmitters", stopped } };
	}

	json NativeParticles::ExperimentPlay(ExperimentState& state, const json& request)
	{
		unsigned started = 0;
		const auto sequenceName = request.value("sequence", std::string{});
		for (const auto& effect : state.effects)
			if (effect->particleObject)
				RE::BSVisit::TraverseScenegraphObjects(effect->particleObject.get(), [&](RE::NiAVObject* object) {
					if (sequenceName.empty()) {
						RE::NiTimeController::StartAnimations(object);
						++started;
					} else {
						for (auto* controller = object->GetControllers(); controller; controller = controller->GetNext())
							if (auto* manager = controller->AsNiControllerManager())
								if (auto* sequence = manager->GetSequenceByName(sequenceName)) {
									sequence->Deactivate(0.0F, false);
									started += sequence->Activate(0, false, 1.0F, 0.0F, nullptr, false);
								}
					}
					return RE::BSVisit::BSVisitControl::kContinue;
				});
		return { { "startedObjects", started } };
	}

	void NativeParticles::ExperimentControls(const json& request)
	{
		if (request.contains("enabled"))
			SetEnabled(request.at("enabled").get<bool>());
		if (request.contains("verbose"))
			verbose.store(request.at("verbose").get<bool>());
		if (request.contains("debugQuads"))
			debugQuads = request.at("debugQuads").get<bool>();
		if (request.contains("measureHook"))
			measureHook.store(request.at("measureHook").get<bool>());
		if (request.contains("lifetimeMultiplier"))
			SetLifetimeMultiplier(request.at("lifetimeMultiplier").get<float>());
		if (request.contains("inboxLimit"))
			experimentInboxLimit.store(std::clamp(request.at("inboxLimit").get<unsigned>(), 1U, Native::kPendingLimit));
		if (request.value("resetMeasurements", false)) {
			hookCalls = 0;
			hookNanoseconds = 0;
			hookMaximum = 0;
			describedNanoseconds = 0;
			examinedParticles = 0;
			measuredUpdates = 0;
			updateNanoseconds = 0;
		}
	}

	json NativeParticles::ExperimentSpawn(ExperimentState& state, const json& request)
	{
		auto* player = globals::game::player;
		if (!player || !player->GetParentCell() || !player->Is3DLoaded())
			return { { "error", "player not loaded" } };
		const auto model = request.at("model").get<std::string>();
		if (model.empty() || model.size() > 260 || model.find("..") != std::string::npos ||
			model.find(':') != std::string::npos || model.front() == '/' || model.front() == '\\' || !model.ends_with(".nif"))
			return { { "error", "expected meshes-relative .nif path" } };
		const auto count = std::min(std::clamp(request.value("count", 1U), 1U, 16U),
			64U - static_cast<unsigned>(std::min<std::size_t>(64, state.activeEffects.size() + state.retiringEffects.size())));
		const auto lifetime = std::clamp(request.value("lifetime", 10.0F), 0.1F, 30.0F);
		const auto scale = std::clamp(request.value("scale", 1.0F), 0.01F, 10.0F);
		const auto flags = std::min(request.value("flags", 7U), 7U);
		auto position = player->GetPosition();
		position += RE::NiPoint3{ std::sin(player->GetAngleZ()) * 250, std::cos(player->GetAngleZ()) * 250, 80 };
		if (request.contains("position")) {
			const auto values = request.at("position").get<std::array<float, 3>>();
			position = { values[0], values[1], values[2] };
		}
		if (!std::isfinite(position.x) || !std::isfinite(position.y) || !std::isfinite(position.z) || !std::isfinite(lifetime) || !std::isfinite(scale))
			return { { "error", "nonfinite spawn parameters" } };
		const auto angles = request.value("rotationDegrees", std::array<float, 3>{});
		if (!std::ranges::all_of(angles, [](float angle) { return std::isfinite(angle); }))
			return { { "error", "nonfinite spawn rotation" } };
		RE::NiMatrix3 rotation;
		rotation.SetEulerAnglesXYZ(RE::deg_to_rad(angles[0]), RE::deg_to_rad(angles[1]), RE::deg_to_rad(angles[2]));
		static std::set<std::string> modelNames;
		if (modelNames.size() >= 256 && !modelNames.contains(model))
			return { { "error", "experiment model limit reached" } };
		const auto& name = *modelNames.insert(model).first;
		unsigned spawned = 0;
		state.effects.clear();
		for (unsigned i = 0; i < count; ++i) {
			auto* effect = RE::BSTempEffectParticle::Spawn(player->GetParentCell(), lifetime, name.c_str(), rotation, position, scale, flags, nullptr);
			if (effect) {
				state.effects.emplace_back(effect);
				state.activeEffects.emplace_back(effect);
				++spawned;
			}
		}
		const auto direction = rotation.GetVectorZ();
		return { { "spawned", spawned }, { "activeTestEffects", state.activeEffects.size() },
			{ "model", model }, { "position", { position.x, position.y, position.z } },
			{ "rotationDegrees", angles }, { "sprayDirection", { direction.x, direction.y, direction.z } } };
	}

	json NativeParticles::BuildExperimentStatus(ExperimentState& state, const json& request)
	{
		const auto& gpu = Core::ParticleRuntime::GetSingleton().Diagnostics();
		json result{ { "enabled", Enabled() }, { "lifetimeMultiplier", LifetimeMultiplier() }, { "accepting", accepting.load() }, { "debugQuads", debugQuads }, { "verbose", Verbose() },
			{ "hooksInstalled", HooksInstalled() },
			{ "systemUpdate", { { "scope", "exact NiParticleSystem vtable" },
								  { "calls", measuredUpdates.load() }, { "nanosecondsIncludingEngine", updateNanoseconds.load() } } },
			{ "imported", imported.load() }, { "rejected", rejected.load() }, { "inboxWaits", inboxWaits.load() }, { "materialFull", materialFull.load() },
			{ "physicsFull", physicsFull.load() }, { "inboxFull", inboxFull.load() },
			{ "hook", { { "enabled", measureHook.load() }, { "calls", hookCalls.load() }, { "nanoseconds", hookNanoseconds.load() },
						  { "maximumNanoseconds", hookMaximum.load() }, { "describeNanoseconds", describedNanoseconds.load() }, { "examinedParticles", examinedParticles.load() } } } };
		if (gpu.valid && feature < Core::kMaxParticleFeatures)
			result["gpu"] = { { "frame", gpu.sampledFrame }, { "live", gpu.liveByFeature[feature] },
				{ "granted", gpu.grantedByFeature[feature] }, { "dropped", gpu.droppedByFeature[feature] }, { "capacity", gpu.capacity } };
		result["activeTestEffects"] = state.activeEffects.size();
		result["hookScheme"] = "pending-batch";
		result["pendingCleanup"] = state.retiringEffects.size();
		result["inboxLimit"] = experimentInboxLimit.load();
		result["pool"] = { { "valid", gpu.valid }, { "allocated", gpu.allocatedCount },
			{ "dynamic", gpu.dynamicCount }, { "persistent", gpu.persistentCount },
			{ "emitters", gpu.activeEmitters }, { "liveByFeature", gpu.liveByFeature } };
		result["ribbons"] = { { "frame", gpu.sampledFrame }, { "particles", gpu.ribbonParticles },
			{ "blocks", gpu.ribbonBlocks }, { "links", gpu.ribbonLinks }, { "singletons", gpu.ribbonSingletons } };
		if (request.value("details", false)) {
			result["activeEffects"] = json::array();
			for (const auto& effect : state.activeEffects)
				result["activeEffects"].push_back({ { "effectID", effect->effectID }, { "age", effect->age }, { "lifetime", effect->lifetime },
					{ "initialized", effect->initialized }, { "loaded", effect->particleObject != nullptr },
					{ "attached", effect->particleObject && effect->particleObject->parent },
					{ "model", effect->modelName ? effect->modelName : "" } });
		}
		return result;
	}

	void NativeParticles::AppendEffectReports(json& result, ExperimentState& experiments, const json& request)
	{
		result["effects"] = json::array();
		const auto& reportedEffects = request.value("allTestEffects", false) ? experiments.activeEffects : experiments.effects;
		for (const auto& effect : reportedEffects) {
			json systems = json::array();
			json sequences = json::array();
			if (effect->particleObject)
				RE::BSVisit::TraverseScenegraphObjects(effect->particleObject.get(), [&](RE::NiAVObject* object) {
					for (auto* controller = object->GetControllers(); controller; controller = controller->GetNext())
						if (auto* manager = controller->AsNiControllerManager())
							for (const auto& sequence : manager->sequenceArray)
								if (sequence)
									sequences.push_back({ { "name", sequence->name.c_str() ? sequence->name.c_str() : "" },
										{ "state", sequence->state.underlying() } });
					if (auto* system = netimmerse_cast<RE::NiParticleSystem*>(object)) {
						auto* data = system->GetParticlesRuntimeData().particleData.get();
						const auto& state = system->GetParticleSystemRuntimeData();
						json modifiers = json::array();
						if (request.value("details", false))
							for (const auto& modifier : state.modifierList)
								if (modifier)
									modifiers.push_back({ { "type", modifier->GetRTTI()->GetName() },
										{ "name", modifier->name.c_str() ? modifier->name.c_str() : "" },
										{ "order", modifier->order.underlying() }, { "active", modifier->active } });
						json controllers = json::array();
						for (auto* controller = system->GetControllers(); controller; controller = controller->GetNext())
							controllers.push_back({ { "type", controller->GetRTTI()->GetName() }, { "active", controller->flags.any(RE::NiTimeController::Flag::kActive) },
								{ "time", controller->scaledTime }, { "start", controller->startTime }, { "last", controller->lastTime } });
						json samples = json::array();
						json lifetimes;
						if (request.value("details", false) && data) {
							const auto& particles = data->GetParticlesRuntimeData();
							const auto* info = data->GetPSysRuntimeData().particleInfo;
							if (info && particles.numVertices && particles.numVertices <= data->maxNumVertices) {
								float minAge = std::numeric_limits<float>::max(), maxAge = 0;
								float minRemaining = std::numeric_limits<float>::max();
								unsigned invalid = 0;
								for (unsigned i = 0; i < particles.numVertices; ++i) {
									if (!std::isfinite(info[i].age) || !std::isfinite(info[i].lifespan)) {
										++invalid;
										continue;
									}
									minAge = std::min(minAge, info[i].age);
									maxAge = std::max(maxAge, info[i].age);
									minRemaining = std::min(minRemaining, info[i].lifespan - info[i].age);
								}
								lifetimes = { { "minAge", minAge }, { "maxAge", maxAge },
									{ "minRemaining", minRemaining }, { "invalid", invalid } };
							}
							if (particles.positions) {
								for (unsigned i = 0; info && i < std::min<unsigned>(4, std::min(particles.numVertices, data->maxNumVertices)); ++i) {
									const auto& p = particles.positions[i];
									const auto& v = info[i].velocity;
									const bool finite = Util::IsFinite(p) && Util::IsFinite(v) && Util::AreFinite(info[i].age, info[i].lifespan);
									samples.push_back({ { "index", i }, { "position", { p.x, p.y, p.z } }, { "velocity", { v.x, v.y, v.z } },
										{ "age", info[i].age }, { "lifespan", info[i].lifespan }, { "finite", finite } });
								}
							}
						}
						systems.push_back({ { "name", system->name.c_str() ? system->name.c_str() : "" }, { "type", system->GetRTTI()->GetName() },
							{ "resetSystem", state.resetSystem }, { "dynamicBounds", state.dynamicBounds }, { "worldspace", state.isWorldspace }, { "modifiers", modifiers },
							{ "capacity", data ? data->maxNumVertices : 0 }, { "samples", samples }, { "lifetimes", lifetimes },
							{ "position", { system->world.translate.x, system->world.translate.y, system->world.translate.z } },
							{ "update", system->GetParticleSystemRuntimeData().lastUpdate }, { "controllers", controllers },
							{ "particles", data ? data->GetParticlesRuntimeData().numVertices : 0 } });
					}
					return RE::BSVisit::BSVisitControl::kContinue;
				});
			result["effects"].push_back({ { "effectID", effect->effectID }, { "age", effect->age }, { "lifetime", effect->lifetime },
				{ "attached", effect->particleObject && effect->particleObject->parent },
				{ "model", effect->modelName ? effect->modelName : "" }, { "loaded", effect->particleObject != nullptr },
				{ "rootType", effect->particleObject ? effect->particleObject->GetRTTI()->GetName() : "" },
				{ "systems", systems }, { "sequences", sequences } });
		}
	}

	void NativeParticles::AppendCacheReports(json& result, const json& request)
	{
		std::unique_lock lock(inboxMutex, std::try_to_lock);
		if (lock.owns_lock()) {
			result["pending"] = pendingCount;
			result["materialCount"] = std::ranges::count_if(slots, [](const auto& slot) { return slot.occupied; });
			result["profileCount"] = std::ranges::count_if(physicsSlots, [](const auto& slot) { return slot.occupied; });
			if (!request.value("details", false))
				return;
			result["materials"] = json::array();
			for (unsigned i = 0; i < slots.size(); ++i)
				if (slots[i].occupied)
					result["materials"].push_back({ { "slot", i }, { "texture", slots[i].textureName }, { "ready", slots[i].ready }, { "imports", slots[i].imports } });
			result["profiles"] = json::array();
			for (unsigned i = 0; i < physicsSlots.size(); ++i)
				if (physicsSlots[i].occupied) {
					const auto& p = physicsSlots[i].profile;
					result["profiles"].push_back({ { "slot", i }, { "ready", physicsSlots[i].ready },
						{ "acceleration", { p.acceleration.x, p.acceleration.y, p.acceleration.z } },
						{ "drag", p.drag }, { "turbulence", p.turbulenceAcceleration }, { "spherical", p.sphericalCount } });
				}
		}
	}

	json NativeParticles::ExperimentStatus(ExperimentState& state, const json& request)
	{
		json result = BuildExperimentStatus(state, request);
		AppendEffectReports(result, state, request);
		AppendCacheReports(result, request);
		return result;
	}
}
#endif
