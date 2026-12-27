#pragma once

#include "Globals.h"
#include "Utils/ActorUtils.h"

#include <RE/N/NiPSysData.h>

#include <cmath>
#include <cstdint>
#include <string_view>

namespace ScreenSpacePhysicalParticles
{
	/** @brief One living particle of a game particle system, in world space. */
	struct LiveParticle
	{
		std::uint16_t index{};
		RE::NiPoint3 center;
		RE::NiPoint3 velocity;  // units per second
		float radius{};
		float age{};
		// Random per particle and constant, so it identifies the particle when the game reorders its arrays.
		float lifespan{};
	};

	/** @brief True while the game updates no particles, as in menus. */
	[[nodiscard]] inline bool IsTimeStopped()
	{
		const auto* main = RE::Main::GetSingleton();
		return (globals::game::ui && globals::game::ui->GameIsPaused()) || (main && main->GetRuntimeData().freezeTime);
	}

	/** @brief The particle arrays of a system when they can be read; otherwise null. Safe right after the game has updated the system. */
	[[nodiscard]] inline const RE::NiPSysData* FindReadableParticles(const RE::NiParticleSystem& a_system)
	{
		const auto* data = a_system.GetParticlesRuntimeData().particleData.get();
		if (!data || std::string_view(data->GetRTTI()->GetName()) != "NiPSysData")
			return nullptr;
		const auto& particles = data->GetParticlesRuntimeData();
		const auto* simulated = static_cast<const RE::NiPSysData*>(data);
		const bool isReadable = particles.numVertices <= data->maxNumVertices && particles.positions && particles.radii && simulated->GetPSysRuntimeData().particleInfo;
		return isReadable ? simulated : nullptr;
	}

	/**
	 * @brief Calls @p a_visit with every living particle that has a valid place and size.
	 * @param a_visit Called with a LiveParticle; returns false to stop.
	 */
	template <class Visit>
	void VisitLiveParticles(const RE::NiParticleSystem& a_system, const RE::NiPSysData& a_data, Visit&& a_visit)
	{
		const auto& particles = a_data.GetParticlesRuntimeData();
		const auto* info = a_data.GetPSysRuntimeData().particleInfo;
		for (std::uint16_t index = 0; index < particles.numVertices; ++index) {
			const LiveParticle particle{ index, a_system.world * particles.positions[index], a_system.world.rotate * info[index].velocity * a_system.world.scale,
				a_system.world.scale * particles.radii[index] * (particles.sizes ? particles.sizes[index] : 1.0F), info[index].age, info[index].lifespan };
			const bool isAlive = Util::IsFinite(particle.center) && std::isfinite(particle.radius) && particle.radius > 0.0F &&
			                     std::isfinite(particle.age) && std::isfinite(particle.lifespan) && particle.age < particle.lifespan;
			if (isAlive && !a_visit(particle))
				return;
		}
	}
}
