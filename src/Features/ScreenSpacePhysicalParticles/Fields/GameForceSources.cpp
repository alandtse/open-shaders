#include "GameForceSources.h"
#include "Features/ScreenSpacePhysicalParticles/ScreenSpacePhysicalParticles.h"
#include "Features/Wind/WindEffects/ProjectileHookDispatcher.h"
#include "Utils/ActorUtils.h"
#include "Utils/MathUtils.h"

#include "WindField.h"

#include <algorithm>
#include <cmath>

namespace ScreenSpacePhysicalParticles
{
	namespace
	{
		constexpr std::uint64_t kProjectileWakeIdentityTag = 0xFFFFFF10ULL;
		constexpr std::uint64_t kProjectileWakeIntervalMs = 33;
		constexpr float kMaximumWakeSpeedUnitsPerSecond = 900.0F;
		constexpr float kWakeRadiusUnits = 96.0F;

		bool GameRunning()
		{
			if (!globals::features::screenSpacePhysicalParticles.IsEnabled())
				return false;
			auto* ui = globals::game::ui;
			return ui && !ui->GameIsPaused();
		}
	}

	GameForceSources& GameForceSources::GetSingleton() noexcept
	{
		static GameForceSources sources;
		return sources;
	}

	void GameForceSources::DataLoaded()
	{
		if (recordsReady.load(std::memory_order_acquire) || !WindField::UsesCoreWind())
			return;
		auto* data = RE::TESDataHandler::GetSingleton();
		if (!data)
			return;
		auto& dispatcher = ProjectileHookDispatcher::GetSingleton();
		dispatcher.AddMotionObserver(this, [](void* a_owner, RE::Projectile& a_projectile, float a_delta) {
			static_cast<GameForceSources*>(a_owner)->OnProjectileUpdate(a_projectile, a_delta);
		});
		for (const auto* projectile : data->GetFormArray<RE::BGSProjectile>()) {
			if (projectile)
				dispatcher.ObserveProjectileType(*projectile, ProjectileHookDispatcher::Event::Motion);
		}
		recordsReady.store(true, std::memory_order_release);
		logger::info("[SSPP] Projectile wakes observe core Wind's projectile hooks");
	}

	void GameForceSources::Update(bool a_active)
	{
		// FormType orders missile, arrow, grenade, beam, flame, cone and barrier consecutively.
		const std::array forces{ settings.missileForce, settings.arrowForce, settings.grenadeForce,
			settings.beamForce, settings.flameForce, settings.coneForce, settings.barrierForce };
		for (std::size_t i = 0; i < forces.size(); ++i)
			projectileForces[i].store(Util::ClampFinite(forces[i], 0.0F, 2.0F, 0.0F),
				std::memory_order_relaxed);
		active.store(a_active, std::memory_order_release);
	}

	void GameForceSources::Reset()
	{
		active.store(false, std::memory_order_release);
		std::scoped_lock lock(recentMutex);
		recent.Reset();
		wakes = 0;
		dropped = 0;
	}

	bool GameForceSources::Accept(std::uint64_t a_identity)
	{
		std::unique_lock lock(recentMutex, std::try_to_lock);
		if (!lock.owns_lock()) {
			dropped.fetch_add(1, std::memory_order_relaxed);
			return false;
		}
		return recent.Accept(a_identity, GetTickCount64(), kProjectileWakeIntervalMs);
	}

	GameForceSources::Statistics GameForceSources::Counters() const noexcept
	{
		return { wakes.load(std::memory_order_relaxed), dropped.load(std::memory_order_relaxed) };
	}

	void GameForceSources::OnProjectileUpdate(RE::Projectile& a_projectile, float a_delta)
	{
		if (!active.load(std::memory_order_acquire) || !std::isfinite(a_delta) || a_delta <= 0.0F || !GameRunning())
			return;
		const auto velocity = a_projectile.GetProjectileRuntimeData().linearVelocity;
		if (!Util::IsFinite(velocity) || velocity.SqrLength() < 1.0F)
			return;
		constexpr auto firstType = static_cast<unsigned>(RE::FormType::ProjectileMissile);
		static_assert(static_cast<unsigned>(RE::FormType::ProjectileBarrier) - firstType + 1 == 7);
		const auto type = static_cast<unsigned>(a_projectile.GetFormType());
		if (type < firstType || type - firstType >= projectileForces.size())
			return;
		const float scale = projectileForces[type - firstType].load(std::memory_order_relaxed);
		const auto identity = (std::uint64_t(a_projectile.GetFormID()) << 32) | kProjectileWakeIdentityTag;
		if (scale <= 0.0F || !Accept(identity))
			return;
		const auto magnitude = velocity.Length();
		const auto direction = velocity / magnitude;
		const auto speed = std::clamp(magnitude * scale, 0.0F, kMaximumWakeSpeedUnitsPerSecond);
		const auto p = a_projectile.GetPosition();
		const bool accepted = WindField::GetSingleton().AddForce(Util::ToFloat3(p), Util::ToFloat3(direction * speed), kWakeRadiusUnits);
		(accepted ? wakes : dropped).fetch_add(1, std::memory_order_relaxed);
	}
}
