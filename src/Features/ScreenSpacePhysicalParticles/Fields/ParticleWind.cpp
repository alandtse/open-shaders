#include "ParticleWind.h"
#include "EnvironmentalFields.h"
#include "Features/ScreenSpacePhysicalParticles/ScreenSpacePhysicalParticles.h"
#include "Features/ScreenSpacePhysicalParticles/SmokeVolume/SmokeVolume.h"
#include "Globals.h"
#include "State.h"
#include "Utils/MathUtils.h"
#include "WindField.h"

#include <RE/B/BSStripParticleSystem.h>
#include <RE/B/BSWindModifier.h>
#include <RE/N/NiMeshParticleSystem.h>
#include <RE/N/NiPSysData.h>

#ifdef DEVBENCH_BRIDGE_ENABLED
#	include <map>
#	include <mutex>
#	include <optional>
#endif

namespace ScreenSpacePhysicalParticles
{
	namespace
	{
		const RE::BSFixedString& ModifierName()
		{
			static const RE::BSFixedString name("SSPPParticleWind");
			return name;
		}

#ifdef DEVBENCH_BRIDGE_ENABLED
		std::atomic_bool measureWind{};
		std::atomic_uint64_t measurementEpoch{};
		std::mutex measurementsMutex;
		std::map<std::uintptr_t, json> measurements;

		struct WindMeasurement
		{
			RE::BSWindModifier* modifier;
			RE::NiPSysData* data;
			std::uint64_t epoch{};
			json row;
			WindMeasurement(RE::BSWindModifier* a_modifier, float a_time, RE::NiPSysData* a_data,
				const std::shared_ptr<const WindFieldSnapshot>& a_snapshot, std::array<float, 2> a_controls) :
				modifier(a_modifier), data(a_data)
			{
				if (!modifier->target || !data)
					return;
				epoch = measurementEpoch.load(std::memory_order_relaxed);
				const auto& system = *modifier->target;
				const auto& particles = data->GetParticlesRuntimeData();
				const auto* info = data->GetPSysRuntimeData().particleInfo;
				if (!info || !particles.positions)
					return;
				row = { { "name", system.name.c_str() ? system.name.c_str() : "" },
					{ "owned", modifier->name == ModifierName() }, { "order", modifier->order.underlying() },
					{ "worldspace", system.GetParticleSystemRuntimeData().isWorldspace },
					{ "scale", system.world.scale }, { "time", a_time },
					{ "frame", globals::state->frameCountAtomic.load(std::memory_order_relaxed) },
					{ "snapshotFrame", a_snapshot ? json(a_snapshot->frame) : json() },
					{ "controls", a_controls }, { "particles", particles.numVertices }, { "samples", json::array() } };
				for (unsigned i = 0; i < std::min<unsigned>(8, std::min(particles.numVertices, data->maxNumVertices)); ++i) {
					const auto p = system.world * particles.positions[i];
					const auto v = system.world.rotate * info[i].velocity * system.world.scale;
					row["samples"].push_back({ { "position", { p.x, p.y, p.z } }, { "before", { v.x, v.y, v.z } },
						{ "lastUpdate", info[i].lastUpdate }, { "dt", ParticleWind::StepSeconds(a_time, info[i].lastUpdate) },
						{ "wind", a_snapshot ? json(a_snapshot->Sample({ p.x, p.y, p.z })) : json() } });
				}
			}
			~WindMeasurement()
			{
				if (row.is_null())
					return;
				const auto& system = *modifier->target;
				const auto* info = data->GetPSysRuntimeData().particleInfo;
				for (unsigned i = 0; i < row["samples"].size(); ++i) {
					const auto v = system.world.rotate * info[i].velocity * system.world.scale;
					row["samples"][i]["after"] = { v.x, v.y, v.z };
				}
				std::unique_lock lock(measurementsMutex, std::try_to_lock);
				if (!lock || !measureWind.load(std::memory_order_relaxed) || epoch != measurementEpoch.load(std::memory_order_relaxed))
					return;
				const auto key = reinterpret_cast<std::uintptr_t>(modifier);
				if (measurements.size() == 128 && !measurements.contains(key))
					measurements.erase(std::min_element(measurements.begin(), measurements.end(),
						[](const auto& a, const auto& b) { return a.second.at("frame") < b.second.at("frame"); }));
				measurements[key] = std::move(row);
			}
		};
#endif

		template <class T>
		struct SystemUpdate
		{
			static void thunk(T* a_system, float a_time)
			{
				auto& wind = ParticleWind::GetSingleton();
				if (wind.Available() && wind.Moves(*a_system)) {
					bool hasWind = false;
					for (const auto& modifier : a_system->GetParticleSystemRuntimeData().modifierList) {
						if (netimmerse_cast<RE::BSWindModifier*>(modifier.get())) {
							hasWind = true;
							break;
						}
					}
					if (!hasWind) {
						if (auto* modifier = RE::BSWindModifier::Create(ModifierName(), 1.0F)) {
							a_system->AddModifier(modifier);
							wind.attachedSystems.fetch_add(1, std::memory_order_relaxed);
						}
					}
				}
				func(a_system, a_time);
			}
			static inline std::size_t size = REL::Relocate<std::size_t>(0x39, 0x39, 0x3A);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct ModifierUpdate
		{
			static bool thunk(RE::BSWindModifier* a_modifier, float a_time, RE::NiPSysData* a_data,
				RE::NiPoint3* a_position, RE::NiPoint3* a_radii, RE::NiColorA* a_rotation)
			{
				if (a_modifier->name != ModifierName()) {
#ifdef DEVBENCH_BRIDGE_ENABLED
					std::optional<WindMeasurement> measurement;
					if (measureWind.load(std::memory_order_relaxed))
						measurement.emplace(a_modifier, a_time, a_data, std::shared_ptr<const WindFieldSnapshot>{}, std::array<float, 2>{});
#endif
					return func(a_modifier, a_time, a_data, a_position, a_radii, a_rotation);
				}
				auto& wind = ParticleWind::GetSingleton();
				const auto snapshot = wind.Snapshot();
				const auto controls = wind.Controls();
#ifdef DEVBENCH_BRIDGE_ENABLED
				std::optional<WindMeasurement> measurement;
				if (measureWind.load(std::memory_order_relaxed))
					measurement.emplace(a_modifier, a_time, a_data, snapshot, controls);
#endif
				if (!snapshot || !a_data || !a_modifier->target)
					return true;
				const auto& system = *a_modifier->target;
				if (!wind.Moves(system))
					return true;
				const bool keepsRising = SmokeVolumes::GetSingleton().FollowsWind(system);
				if (!std::isfinite(system.world.scale) || std::abs(system.world.scale) < Util::kNearZeroScaleEpsilon)
					return true;
				const auto worldToLocal = system.world.rotate.Transpose();
				auto* info = a_data->GetPSysRuntimeData().particleInfo;
				const auto& data = a_data->GetParticlesRuntimeData();
				if (!info || !data.positions)
					return true;
				if (controls[0] <= 0)
					return true;
				const float cosine = std::cos(controls[1]), sine = std::sin(controls[1]);
				const auto count = std::min(data.numVertices, a_data->maxNumVertices);
				float previousDelta = -1.0F, response = 0.0F;
				for (std::uint16_t i = 0; i < count; ++i) {
					const float dt = ParticleWind::StepSeconds(a_time, info[i].lastUpdate);
					if (dt <= 0)
						continue;
					if (dt != previousDelta) {
						previousDelta = dt;
						response = ParticleWind::Response(dt);
					}
					// World-space emission resets rotation/translation, but retains scale.
					const auto position = system.world * data.positions[i];
					const auto velocity = snapshot->Sample({ position.x, position.y, position.z });
					if (velocity[3] <= 0)
						continue;
					RE::NiPoint3 target{ cosine * velocity[0] - sine * velocity[1], sine * velocity[0] + cosine * velocity[1], velocity[2] };
					target *= controls[0];
					if (keepsRising)
						target.z = (system.world.rotate * info[i].velocity).z * system.world.scale;
					target = (worldToLocal * target) / system.world.scale;
					if (Util::IsFinite(target))
						info[i].velocity += (target - info[i].velocity) * response;
				}
				return true;
			}
			static constexpr std::size_t size = 0x25;
			static inline REL::Relocation<decltype(thunk)> func;
		};
	}

	ParticleWind& ParticleWind::GetSingleton() noexcept
	{
		static ParticleWind wind;
		return wind;
	}

#ifdef DEVBENCH_BRIDGE_ENABLED
	json ParticleWind::Experiment(const json& a_request)
	{
		auto& field = EnvironmentalFields::GetSingleton();
		if (a_request.contains("directionalForce"))
			field.SetDebugEmitterEnabled(a_request.at("directionalForce").get<bool>());
		std::lock_guard lock(measurementsMutex);
		if (a_request.contains("enabled"))
			measureWind.store(a_request.at("enabled").get<bool>(), std::memory_order_relaxed);
		if (a_request.value("reset", false)) {
			measurementEpoch.fetch_add(1, std::memory_order_relaxed);
			measurements.clear();
		}
		json rows = json::array();
		for (const auto& [id, row] : measurements) rows.push_back(row);
		const auto current = Snapshot();
		return { { "measuring", measureWind.load() }, { "available", Available() },
			{ "directionalForce", field.DebugEmitterEnabled() },
			{ "enabled", Available() }, { "controls", Controls() },
			{ "frame", globals::state->frameCountAtomic.load(std::memory_order_relaxed) },
			{ "snapshotFrame", current ? json(current->frame) : json() }, { "systems", rows } };
	}
#endif

	void ParticleWind::InstallHooks()
	{
		static bool installed = false;
		if (std::exchange(installed, true))
			return;
		static_cast<void>(ModifierName());
		static_cast<void>(GetSingleton());
		stl::write_vfunc<RE::BSWindModifier, ModifierUpdate>();
		stl::write_vfunc<RE::NiParticleSystem, SystemUpdate<RE::NiParticleSystem>>();
		stl::write_vfunc<RE::NiMeshParticleSystem, SystemUpdate<RE::NiMeshParticleSystem>>();
		stl::write_vfunc<RE::BSStripParticleSystem, SystemUpdate<RE::BSStripParticleSystem>>();
	}

	bool ParticleWind::Available() const noexcept
	{
		return globals::features::screenSpacePhysicalParticles.IsEnabled() && available.load(std::memory_order_acquire);
	}

	bool ParticleWind::Needed() const
	{
		return settings.enabled || SmokeVolumes::GetSingleton().HasWork();
	}

	bool ParticleWind::Moves(const RE::NiParticleSystem& a_system) const
	{
		return everySystem.load(std::memory_order_relaxed) || SmokeVolumes::GetSingleton().FollowsWind(a_system);
	}

	void ParticleWind::Update(bool a_running, const WindField& a_field, std::uint32_t a_frame)
	{
		everySystem.store(settings.enabled, std::memory_order_relaxed);
		if (!a_running || !Needed() || !a_field.Ready()) {
			Clear();
			snapshot.TryPublish({});
			return;
		}
		const auto currentEpoch = epoch.load(std::memory_order_relaxed);
		if (currentEpoch != readbackEpoch) {
			readback.Reset();
			readbackEpoch = currentEpoch;
		}
		const std::array values{
			Util::ClampFinite(settings.multiplier, ParticleWind::SettingsLimits::kMultiplierMin, ParticleWind::SettingsLimits::kMultiplierMax, 0.0F),
			RE::deg_to_rad(Util::ClampFinite(settings.directionOffset, ParticleWind::SettingsLimits::kDirectionOffsetMin, ParticleWind::SettingsLimits::kDirectionOffsetMax, 0.0F))
		};
		controls.store(std::bit_cast<std::uint64_t>(values), std::memory_order_relaxed);
		if (auto completed = readback.Poll(globals::d3d::context)) {
			if (completed->epoch == currentEpoch && snapshot.TryPublish(std::move(completed)))
				available.store(true, std::memory_order_release);
		}
		WindFieldSnapshot mapping;
		mapping.frame = a_frame;
		mapping.epoch = currentEpoch;
		std::array<ID3D11ShaderResourceView*, WindField::kCascadeCount> views{};
		for (unsigned i = 0; i < WindField::kCascadeCount; ++i) {
			const auto& cascade = a_field.Cascade(i);
			mapping.cascades[i].origin = { cascade.origin.x, cascade.origin.y, cascade.origin.z };
			mapping.cascades[i].cellSize = cascade.cellSize;
			views[i] = a_field.SRV(i);
		}
		readback.Queue(globals::d3d::device, globals::d3d::context, views, mapping, a_field.Revision());
	}
}
