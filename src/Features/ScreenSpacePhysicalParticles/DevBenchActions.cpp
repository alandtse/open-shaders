#include "Features/ScreenSpacePhysicalParticles/Actors/ActorCoatings.h"
#include "Features/ScreenSpacePhysicalParticles/Collision/ActorCollisionProvider.h"
#include "Features/ScreenSpacePhysicalParticles/Core/ParticleRuntime.h"
#include "Features/ScreenSpacePhysicalParticles/Fields/ParticleWind.h"
#include "Features/ScreenSpacePhysicalParticles/Flames/FlameCards.h"
#include "Features/ScreenSpacePhysicalParticles/NativeParticles/NativeParticles.h"
#include "Features/ScreenSpacePhysicalParticles/RadialDepthCubemap.h"
#include "Features/ScreenSpacePhysicalParticles/ScreenSpacePhysicalParticles.h"
#include "Features/ScreenSpacePhysicalParticles/SmokeVolume/SmokeVolume.h"
#include "Profiler.h"
#include "Utils/DevBenchUx.h"
#include "Utils/Game.h"

#include <cmath>

namespace
{
	using ScreenSpacePhysicalParticles::Core::ParticleRuntime;

	constexpr std::uint32_t kMaxReorderInterval = 64;
	// The nativeExperiment command and nativeStatus query both run on the render thread.
	json lastNativeExperiment;

	json ParticleStats()
	{
		const auto& runtime = ParticleRuntime::GetSingleton();
		const auto& d = runtime.Diagnostics();
		json features = json::array();
		for (const auto& info : runtime.FeatureInfos()) {
			features.push_back({ { "key", info.stableKey },
				{ "live", info.liveParticles },
				{ "max", info.maximumLiveParticles },
				{ "requested", info.requestedParticles },
				{ "granted", info.grantedParticles },
				{ "dropped", info.droppedParticles } });
		}
		const auto& sspp = globals::features::screenSpacePhysicalParticles;
		json renderers = json::array();
		for (const auto& info : runtime.RendererInfos()) {
			renderers.push_back({ { "key", info.stableKey },
				{ "enabled", info.enabled },
				{ "ready", info.ready },
				{ "active", sspp.SimulationActive() && info.active },
				{ "visible", info.visibleCount } });
		}
		const auto& radial = ScreenSpacePhysicalParticles::RadialDepthCubemap::GetSingleton();
		const auto& player = ScreenSpacePhysicalParticles::ActorCollisionProvider::GetSingleton();
		json collision{ { "radialDepth", { { "ready", radial.Ready() }, { "geometry", radial.CapturedGeometryCount() }, { "terrain", radial.CapturedTerrainCount() }, { "static", radial.CapturedStaticCount() }, { "lastCaptureFrame", radial.LastCaptureFrame() } } },
			{ "actorCapsules", { { "ready", player.Ready() }, { "count", player.Count() } } } };
		const auto& wind = ScreenSpacePhysicalParticles::ParticleWind::GetSingleton();
		json hooks{ { "nativeWind", { { "available", wind.Available() }, { "attachedSystems", wind.attachedSystems.load(std::memory_order_relaxed) } } } };
		return json{ { "ready", runtime.Ready() },
			{ "simulating", sspp.SimulationActive() },
			{ "capturesActive", sspp.CapturesActive() },
			{ "fieldsActive", sspp.FieldsActive() },
			{ "emptySeconds", runtime.EmptySeconds() },
			{ "frame", runtime.FrameCounter() },
			{ "profilerSlotRefusals", globals::profiler ? globals::profiler->GetSlotRefusals() : 0U },
			{ "sampledFrame", d.sampledFrame },
			{ "capacity", d.capacity },
			{ "allocated", d.allocatedCount },
			{ "dynamic", d.dynamicCount },
			{ "persistent", d.persistentCount },
			{ "visible", d.visibleCount },
			{ "culled", d.culledCount },
			{ "frustumCulled", d.frustumCulled },
			{ "distanceCulled", d.distanceCulled },
			{ "requested", d.requestedParticles },
			{ "granted", d.grantedParticles },
			{ "dropped", d.droppedParticles },
			{ "features", std::move(features) },
			{ "renderers", std::move(renderers) },
			{ "collision", std::move(collision) },
			{ "hooks", std::move(hooks) } };
	}
}

bool ScreenSpacePhysicalParticlesFeature::EmitDebugBurst()
{
	auto* player = globals::game::player;
	if (!player)
		return false;
	const auto eye = Util::GetEyePosition(0);
	const auto angle = player->GetAngleZ();
	const float3 direction{ std::sin(angle), std::cos(angle), 0.18F };
	return ParticleRuntime::GetSingleton().QueueDebugBurst({ eye.x, eye.y, eye.z }, direction);
}

void ScreenSpacePhysicalParticlesFeature::RegisterUxActions()
{
	FEATURE_COMMAND("emitDebugBurst",
		"Queue the white debug burst in front of the player, as the settings button does.",
		[](Feature* feature, const json&) {
			auto* self = static_cast<ScreenSpacePhysicalParticlesFeature*>(feature);
			self->debugBurstRejected = !self->EmitDebugBurst();
		});
	FEATURE_COMMAND("resetParticlePool",
		"Clear every live particle in the shared pool.",
		[](Feature*, const json&) { ParticleRuntime::GetSingleton().Reset(); });
	FEATURE_QUERY("particleStats",
		"Shared particle runtime state: whether the simulation, the captures and the wind field are running or idle, seconds since the pool emptied, frames simulated, and per renderer whether the last simulated frame drew it (active) or skipped it because nothing it draws exists. Counters from the latest GPU readback: pool occupancy, visible and culled counts, per-client and per-renderer totals, whether the radial depth capture and actor capsule hooks produced data, native particle wind and gameplay force-source counters, and how many profiler passes were refused for slot capacity.",
		[](const Feature*, const json&) -> json { return ParticleStats(); });
	FEATURE_QUERY("actorSurfaces",
		"Actor collision state from the game thread: per-actor capsules, native colliders, skinned meshes and partitions, and capsule preparation timings.",
		[](const Feature*, const json&) -> json { return ScreenSpacePhysicalParticles::ActorCollisionProvider::GetSingleton().Inspect(); });
	FEATURE_QUERY("actorCoatings",
		"Actor coating allocations: mode, resident actors and surfaces, lookup and coating memory in MiB, rejected surfaces and draws.",
		[](const Feature*, const json&) -> json { return ScreenSpacePhysicalParticles::ActorCoatings::GetSingleton().Inspect(); });
	FEATURE_COMMAND("captureActorSurfaces",
		"Session-only actor coating capture control. Args: capture (bool) forces or releases the coating capture, dump (bool) writes coatings.dds and the actor collision inputs once to SSPP-actors under the SKSE log directory, clear (bool) wipes the paint of every resident actor surface on the next frame so a material swap starts from bare surfaces.",
		[](Feature*, const json& args) {
			auto& coatings = ScreenSpacePhysicalParticles::ActorCoatings::GetSingleton();
			if (args.value("clear", false))
				coatings.clearRequested.store(true);
			if (args.contains("capture") && args.at("capture").is_boolean())
				coatings.requested.store(args.at("capture").get<bool>());
			if (args.value("dump", false))
				coatings.dumpRequested.store(true);
		});
	FEATURE_COMMAND("setReorderInterval",
		"Session-only particle reordering cadence for profiling. Args: interval (integer 0-64, frames between reorders; 0 disables reordering).",
		[](Feature*, const json& args) {
			const auto interval = args.value("interval", -1);
			if (interval < 0 || interval > static_cast<int>(kMaxReorderInterval)) {
				logger::warn("[SSPP] setReorderInterval needs an interval between 0 and {}", kMaxReorderInterval);
				return;
			}
			ParticleRuntime::GetSingleton().SetReorderInterval(static_cast<std::uint32_t>(interval));
		});
	FEATURE_COMMAND("tuneSmokeVolumes",
		"Volumetric campfire smoke controls. Args: enabled (bool); session-only look values extinctionScale (0-20), noiseFrequency (0-1 per unit), erosion (0-1), churn (0-5), albedo (0-1), sunScatter (0-5), pointLightScatter (0-5), jitter (0-1 of a step), nearFadeDistance (0-500 units from the eye), stepLimit (1-128 samples per ray) and roofSpread (bool, smoke spreads out below roofs instead of passing through).",
		[](Feature*, const json& args) { ScreenSpacePhysicalParticles::SmokeVolumes::GetSingleton().Tune(args); });
	FEATURE_QUERY("smokeVolumes",
		"Volumetric campfire smoke state: tracked fires with their live puff counts, world bounds and voxel sizes, volumes and puffs spread along a roof drawn last frame, known roofs, shader failure and tuning.",
		[](const Feature*, const json&) -> json { return ScreenSpacePhysicalParticles::SmokeVolumes::GetSingleton().Inspect(); });
	FEATURE_COMMAND("tuneFlameCards",
		"Controls of flames drawn as standing cards. Args: enabled (bool); session-only nearFadeDistance (0-500 units from the eye).",
		[](Feature*, const json& args) { ScreenSpacePhysicalParticles::FlameCards::GetSingleton().Tune(args); });
	FEATURE_QUERY("flameCards",
		"State of flames drawn as standing cards: tracked particle systems with their flame count, first flame, material and distance fade, systems and flames drawn last frame, shader failure and tuning.",
		[](const Feature*, const json&) -> json { return ScreenSpacePhysicalParticles::FlameCards::GetSingleton().Inspect(); });
#ifdef DEVBENCH_BRIDGE_ENABLED
	FEATURE_COMMAND("windExperiment",
		"Session-only native particle wind diagnostics; read the samples with the windSamples query. Args: enabled (bool) starts or stops bounded modifier sampling, reset (bool) clears samples, directionalForce (bool) toggles the player-heading debug emitter that uses the field's DebugStrength, DebugRadius and DebugPitch settings. Never saves settings.",
		[](Feature*, const json& args) { ScreenSpacePhysicalParticles::ParticleWind::GetSingleton().Experiment(args); });
	FEATURE_QUERY("windSamples",
		"Native particle wind samples: per system world positions, sampled grid velocity, time steps and velocity before and after each wind modifier, plus whether sampling and the directional debug force are on.",
		[](const Feature*, const json&) -> json { return ScreenSpacePhysicalParticles::ParticleWind::GetSingleton().Experiment(json::object()); });
	FEATURE_COMMAND("nativeExperiment",
		"Session-only native particle import experiments. Args: action (status, controls, spawn, play, stopEmission, duration, move, clear, impacts, impact). status takes details; controls takes enabled, verbose, debugQuads, measureHook, lifetimeMultiplier (0.1-10), inboxLimit (1-16384) and resetMeasurements; spawn takes a meshes-relative model (.nif), count (1-16), lifetime (0.1-30 s), scale (0.01-10), flags (0-7), position and rotationDegrees (Euler XYZ; local +Z is the spray axis); duration takes remainingSeconds (0.1-180); duration, move and stopEmission take allTestEffects to act on every active test effect; move takes delta (-512..512 per axis); play takes an optional sequence name; impacts takes a filter; impact takes formID, direction, length (1-4096) and node. spawn is capped at 16 per request and 64 active test effects. nativeStatus returns the last result as lastAction. Never saves settings.",
		[](Feature*, const json& args) { lastNativeExperiment = ScreenSpacePhysicalParticles::NativeParticles::GetSingleton().Experiment(args); });
	FEATURE_QUERY("nativeStatus",
		"Native particle import admission, hook timings and asynchronous GPU counts. Args: details (bool) adds materials, native particle samples and lifetime ranges.",
		[](const Feature*, const json& args) -> json {
			auto status = ScreenSpacePhysicalParticles::NativeParticles::GetSingleton().Experiment({ { "action", "status" }, { "details", args.value("details", false) } });
			status["lastAction"] = lastNativeExperiment;
			return status;
		});
#endif
}
