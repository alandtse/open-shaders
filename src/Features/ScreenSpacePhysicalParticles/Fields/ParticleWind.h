#pragma once

#include "Utils/MathUtils.h"
#include "WindFieldReadback.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstdint>
#include <numbers>

namespace ScreenSpacePhysicalParticles
{
	class WindField;
	class ParticleWind final
	{
	public:
		struct Settings
		{
			bool enabled{};
			float multiplier{ 1.0F };
			float directionOffset{};  // Degrees counterclockwise in world XY.
		};

		/** @brief Bounds shared by the particle wind sliders and the code that clamps the persisted values. */
		struct SettingsLimits
		{
			static constexpr float kMultiplierMin = 0.0F, kMultiplierMax = 20.0F;
			static constexpr float kDirectionOffsetMin = -180.0F, kDirectionOffsetMax = 180.0F;
		};

		/** @brief Process-wide adapter instance. */
		static ParticleWind& GetSingleton() noexcept;
		/** @brief Installs the particle-system and wind-modifier hooks. */
		static void InstallHooks();
#ifdef DEVBENCH_BRIDGE_ENABLED
		/** @brief Devbench experiment: toggles measurement and returns the sampled wind rows. */
		json Experiment(const json& a_request);
#endif
		/** @brief Publishes controls, polls the readback and queues the wind snapshot for this frame. */
		void Update(bool a_running, const WindField& a_field, std::uint32_t a_frame);
		/** @brief Invalidates the published snapshot. */
		void Clear() noexcept
		{
			epoch.fetch_add(1, std::memory_order_relaxed);
			available.store(false, std::memory_order_release);
		}
		/** @brief True when the feature is enabled and a GPU snapshot has been published. */
		bool Available() const noexcept;
		/** @brief True while the wind must be simulated for the game's own particles. */
		[[nodiscard]] bool Needed() const;
		/** @brief True when the wind may push this system: every system with the setting on, otherwise only campfire smoke while volumes are on. */
		[[nodiscard]] bool Moves(const RE::NiParticleSystem& a_system) const;
		/** @brief The published wind snapshot for the current epoch, or null while unavailable. */
		std::shared_ptr<const WindFieldSnapshot> Snapshot() const noexcept
		{
			if (!Available())
				return {};
			auto result = snapshot.TryRead();
			return result && result->epoch == epoch.load(std::memory_order_relaxed) ? result : nullptr;
		}
		/** @brief The multiplier and direction offset last published to the wind modifiers. */
		std::array<float, 2> Controls() const noexcept
		{
			return std::bit_cast<std::array<float, 2>>(controls.load(std::memory_order_relaxed));
		}
		/** @brief Elapsed time since a particle's last update, clamped to a usable step. */
		static float StepSeconds(float a_time, float a_lastUpdate) noexcept
		{
			const float delta = a_time - a_lastUpdate;
			return Util::ClampFinite(delta, 0.0F, 0.25F, 0.0F);
		}
		/** @brief Fraction of the remaining velocity error removed in a_delta seconds by an exponential response. */
		static float Response(float a_delta) noexcept { return -std::expm1(-a_delta); }

		Settings settings;
		std::atomic_uint32_t attachedSystems{};  // Cumulative attachments, not a live-system count.

	private:
		WindFieldReadback readback;
		WindFieldSnapshotMailbox snapshot;
		std::atomic_bool available{}, everySystem{};
		std::atomic_uint64_t controls{}, epoch{};
		std::uint64_t readbackEpoch{};
		static_assert(std::atomic_uint64_t::is_always_lock_free);
	};
}
