#include "WeaponForceSource.h"
#include "Features/ScreenSpacePhysicalParticles/ScreenSpacePhysicalParticles.h"

#include "GameForceSources.h"
#include "SwingSuppression.h"
#include "WindField.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <mutex>

// Animation events live on TESObjectREFR's third vtable base; event.holder needs no runtime offset.
namespace ScreenSpacePhysicalParticles
{
	namespace
	{
		SwingSuppression swingSuppression;
		std::mutex swingMutex;
		std::array<RE::ActorHandle, 64> pendingSwings{};
		std::uint32_t pendingSwingCount{};
		std::atomic_bool active{};
		std::atomic<float> impulseStrength{ 120.0F };
		std::atomic<float> impulseRadius{ 90.0F };

		template <bool Player>
		struct AnimationEventHook
		{
			static RE::BSEventNotifyControl thunk(
				RE::BSTEventSink<RE::BSAnimationGraphEvent>* a_sink,
				const RE::BSAnimationGraphEvent* a_event,
				RE::BSTEventSource<RE::BSAnimationGraphEvent>* a_source)
			{
				if (a_event)
					WeaponForceSource::OnAnimationEvent(*a_event);
				return func(a_sink, a_event, a_source);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
	}

	void WeaponForceSource::InstallHooks()
	{
		static bool installed{};
		if (installed)
			return;
		stl::write_vfunc<1, AnimationEventHook<false>>(RE::VTABLE_Character[2]);
		stl::write_vfunc<1, AnimationEventHook<true>>(RE::VTABLE_PlayerCharacter[2]);
		installed = true;
		logger::info("[SSPP] Actor animation force observers installed (Collision_Add / hitFrame)");
	}

	void WeaponForceSource::OnAnimationEvent(const RE::BSAnimationGraphEvent& a_event)
	{
		if (!globals::features::screenSpacePhysicalParticles.IsEnabled() || !active.load(std::memory_order_acquire) || !a_event.holder)
			return;
		const auto& tag = a_event.tag;
		const std::uint8_t trigger = tag == "Collision_Add" ? 1 : tag == "hitFrame" ? 2 :
		                                                                              0;
		const bool reset = tag == "Collision_AttackStart" || tag == "Collision_Start" ||
		                   tag == "Collision_AttackEnd" || tag == "Collision_Cancel" ||
		                   tag == "attackStop" || tag == "staggerStart";
		if (!trigger && !reset)
			return;
		auto* actor = a_event.holder->As<RE::Actor>();
		if (!actor || !actor->Is3DLoaded())
			return;
		if (auto* ui = globals::game::ui; !ui || ui->GameIsPaused())
			return;
		const auto handle = actor->GetHandle();
		const auto actorID = actor->GetFormID();
		std::unique_lock lock(swingMutex, std::try_to_lock);
		if (!lock.owns_lock() || !active.load(std::memory_order_acquire))
			return;
		const auto now = SwingSuppression::Clock::now();
		if (reset) {
			(void)swingSuppression.Begin(actorID, 0, now);
			return;
		}
		if (!swingSuppression.Begin(actorID, trigger, now))
			return;
		if (pendingSwingCount < pendingSwings.size())
			pendingSwings[pendingSwingCount++] = handle;
	}

	void WeaponForceSource::Reset()
	{
		active.store(false, std::memory_order_release);
		std::scoped_lock lock(swingMutex);
		swingSuppression.Reset();
		pendingSwings = {};
		pendingSwingCount = 0;
	}

	void WeaponForceSource::Update(float a_deltaTime, WindField& a_field)
	{
		impulseStrength.store(std::clamp(strength, 0.0F, 2000.0F), std::memory_order_relaxed);
		const float minimumRadius = 2.0F * a_field.Cascade(0).cellSize;
		impulseRadius.store(std::max(std::clamp(radius, 16.0F, 512.0F), minimumRadius),
			std::memory_order_relaxed);
		active.store(a_deltaTime > 0.0F && a_field.settings.enabled && a_field.Ready() &&
						 std::isfinite(strength) && strength > 0.0F && std::isfinite(radius),
			std::memory_order_release);
		std::array<RE::ActorHandle, 64> requests{};
		std::uint32_t count{};
		{
			std::unique_lock lock(swingMutex, std::try_to_lock);
			if (!lock.owns_lock())
				return;
			count = pendingSwingCount;
			std::copy_n(pendingSwings.begin(), count, requests.begin());
			pendingSwingCount = 0;
		}
		if (!globals::features::screenSpacePhysicalParticles.IsEnabled() || !active.load(std::memory_order_acquire))
			return;
		for (std::uint32_t i = 0; i < count; ++i) {
			auto actor = requests[i].get();
			if (!actor || !actor->Is3DLoaded())
				continue;
			const float heading = actor->GetAngleZ();
			const float height = actor->GetHeight();
			if (!std::isfinite(heading) || !std::isfinite(height))
				continue;
			const RE::NiPoint3 forward{ std::sin(heading), std::cos(heading), 0.0F };
			const auto position = actor->GetPosition() +
			                      forward * (std::clamp(radius, 16.0F, 512.0F) * 0.6F) +
			                      RE::NiPoint3{ 0.0F, 0.0F, std::clamp(height, 32.0F, 512.0F) * 0.6F };
			const auto velocity = forward * impulseStrength.load(std::memory_order_relaxed);
			(void)a_field.AddForce({ position.x, position.y, position.z },
				{ velocity.x, velocity.y, velocity.z }, impulseRadius.load(std::memory_order_relaxed));
		}
	}
}
