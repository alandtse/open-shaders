#pragma once

#include "EngineFix.h"
#include "Globals.h"

#include <array>

/**
 * @brief Steadies the sun's shadow cascades while keeping the engine's own shadow maps.
 *
 * Every cascade is fitted to a texel-snapped bounding sphere of its view slice, so its texel size
 * and grid stay fixed while the camera turns and shadows stop shimmering. VR keeps the engine's own
 * cascade placement and cache, see EngineCachesSunCascades().
 */
struct ShadowCascadeStabilityFix : EngineFix
{
	/** @brief Returns the human-readable name of this fix. */
	std::string GetName() override { return "Shadow Cascade Stability Fix"; }

	/** @brief Hooks BSShadowDirectionalLight::UpdateCamera to place the sun cascades. */
	void Install() override;

	/** @brief Cascades the engine draws for the sun at most (`iNumSplits`). */
	static constexpr uint32_t kMaxCascades = 3;

	/**
	 * @brief Reports whether the engine places and caches the sun cascades itself, so this fix leaves them alone.
	 * @details VR spreads each cascade's static casters over several frames and draws actors on top every frame,
	 * and its cameras render from per-eye frusta this fix does not place.
	 */
	static bool EngineCachesSunCascades() { return globals::game::isVR; }

	/**
	 * @brief Reports whether terrain is left out of the cascade an accumulator fills.
	 * @param accumulator The shadow map accumulator collecting casters.
	 * @return True for the farthest sun cascade while Terrain Shadows covers the worldspace.
	 */
	static bool SkipsTerrain(const RE::BSShaderAccumulator* accumulator);

private:
	/** @brief The bounding sphere of one cascade's view slice in the light camera's basis. */
	struct Fit
	{
		float u = 0, v = 0, w = 0;  // sphere centre along the light camera's right, up and view axes
		float radius = 0;
	};

	/** @brief Runs after the engine placed every cascade camera for this frame. */
	static void OnCamerasUpdated(RE::BSShadowDirectionalLight* light, const RE::NiCamera* viewCamera);
	/** @brief Records the farthest engine-cached VR cascade's accumulators for SkipsTerrain. */
	static void RecordEngineAccumulators(const RE::BSShadowDirectionalLight& light);
	/** @brief Bounding sphere of the view slice [a_near, a_far] in the light camera's basis. */
	static Fit FitSlice(const RE::NiCamera* viewCamera, const RE::NiCamera* lightCamera, float a_near, float a_far);
	/** @brief Re-places a cascade camera on a texel-snapped square and culls to that square. */
	static void PlaceCascade(RE::BSShadowLight::ShadowmapDescriptor& desc, const Fit& fit);
	/** @brief Size of the sun shadow map array's slices in texels. */
	static uint32_t GetShadowMapSize();

	/** @brief Accumulators of the farthest sun cascade; null with a single cascade. Flat fills one; VR has one for static and one for moving casters. */
	static inline std::array<const RE::BSShaderAccumulator*, 2> farAccumulators{};
	static inline uint32_t shadowMapSize = 0;

	struct BSShadowDirectionalLight_UpdateCamera
	{
		static bool thunk(RE::BSShadowDirectionalLight* light, const RE::NiCamera* viewCamera);
		static inline REL::Relocation<decltype(thunk)> func;
	};
};
