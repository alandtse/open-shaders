#pragma once

#include "WindField.h"

#include <atomic>

namespace ScreenSpacePhysicalParticles
{
	/** @brief Owns the voxel boundary clipmap, the wind solver, gameplay force sources and their settings UI. */
	class EnvironmentalFields final
	{
	public:
		static EnvironmentalFields& GetSingleton() noexcept;
		/** @brief Creates the clipmap and wind field GPU resources. */
		void SetupResources();
		/** @brief Advances the boundary clipmap, wind field and wind snapshot from unpaused game time. */
		void Update(float a_deltaTime);
		/** @brief True when collision captures must run for the wind field or a debug view. */
		bool NeedsCollisionCaptures() const noexcept { return WindField::GetSingleton().settings.enabled || voxels.settings.debug || forceDebug; }
		/** @brief True while a debug view or the debug force needs the fields although no particle samples them. */
		bool DebugActive() const noexcept { return voxels.settings.debug || forceDebug || debugEmitterEnabled.load(std::memory_order_acquire); }
		/** @brief Draws the boundary cells and force arrows into the world camera's view. */
		void DrawDebug(ID3D11Buffer* a_camera, ID3D11Buffer* a_stereo);
		/** @brief Requests a reset of the fields on the render thread. */
		void Reset() noexcept;
		/** @brief Clears the fields at once, on the render thread, so nothing samples old wind while they are not updated. */
		void ResetWorld();
		/** @brief Drops the cached field shaders so they recompile on the next update. */
		void ClearShaderCache();
		/** @brief Draws the wind field settings pages. */
		void DrawSettings();
#ifdef DEVBENCH_BRIDGE_ENABLED
		void SetDebugEmitterEnabled(bool a_enabled) noexcept { debugEmitterEnabled.store(a_enabled, std::memory_order_release); }
		bool DebugEmitterEnabled() const noexcept { return debugEmitterEnabled.load(std::memory_order_acquire); }
#endif
		/** @brief Applies saved wind, force and boundary settings, clamping every value. */
		void LoadSettings(const json& a_json);
		/** @brief Serializes the wind, force and boundary settings. */
		json SaveSettings() const;
		/** @brief Restores every field setting to its default. */
		void RestoreDefaults();

	private:
		/** @brief Bounds shared by the debug force sliders and the loader that clamps the persisted values. */
		static constexpr float kForceDebugOpacityMin = 0.0F, kForceDebugOpacityMax = 1.0F;
		static constexpr float kDebugStrengthMin = 0.0F, kDebugStrengthMax = 2000.0F;
		static constexpr float kDebugRadiusMin = 16.0F, kDebugRadiusMax = 2048.0F;
		static constexpr float kDebugPitchMin = -90.0F, kDebugPitchMax = 90.0F;

		void DrawSimulationPage();
		void DrawGridPage();
		void DrawParticleWindPage();
		void DrawDebugPage();
		void UpdateDebugEmitter(RE::PlayerCharacter& a_player);
		void UpdateAmbientWind(const RE::TESObjectCELL& a_cell);

		VoxelClipmap voxels;
		WindField::EmitterHandle debugEmitter{};
		std::atomic_bool resetPending{};
		std::uint32_t worldKey{};
		bool forceDebug{};
		float forceDebugOpacity{ 0.18F };
		std::atomic_bool debugEmitterEnabled{};
		float debugStrength{ 300.0F };
		float debugRadius{ 200.0F };
		float debugPitch{};
	};
}
