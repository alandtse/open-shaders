#pragma once

/**
 * @brief Keeps the whole VR view inside the sun shadow cascades.
 *
 * The engine fits the cascades to the camera frustum's top and right edges mirrored about the view
 * axis. That only holds for a symmetric frustum, so an HMD loses the shadows along the bottom of its
 * view. This fix widens the frustum to the larger of each opposing pair for the duration of the fit.
 */
struct ShadowmapCascadeFrustumFix : EngineFix
{
	/** @brief Returns the human-readable name of this fix. */
	std::string GetName() override { return "Shadowmap Cascade Frustum Fix"; }

	/** @brief Hooks the directional light's camera update in VR. */
	void Install() override;

	/** @brief Developer-mode A/B switch, never saved. */
	static inline std::atomic<bool> disabledForTesting = false;

private:
	struct BSShadowDirectionalLight_UpdateCamera
	{
		static bool thunk(RE::BSShadowDirectionalLight* dirLight, const RE::NiCamera* viewCamera);
		static inline REL::Relocation<decltype(thunk)> func;
	};
};
