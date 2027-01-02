#pragma once

/**
 * Skips the engine's per-frame attach walk for dynamic lights whose state has not changed.
 *
 * The engine re-enables every dynamic point light each frame, and each call re-walks the scene to rebuild that light's
 * attached-geometry list. Clustered lighting lights world surfaces from its own light buffers and reads only a light's own room and
 * portal data, so an unchanged light's walk reproduces the previous frame.
 */
namespace LightAttach
{
	struct Settings
	{
		bool SkipRedundantLightAttach = true;
		int LightAttachRefreshFrames = 60;

		/** @brief Longest run of frames an unchanged light is skipped; 0 when skipping is off. */
		[[nodiscard]] std::uint32_t RefreshFrames() const { return SkipRedundantLightAttach ? static_cast<std::uint32_t>(LightAttachRefreshFrames) : 0; }
	};

	/** @brief Keeps the refresh interval within its supported range. */
	void Sanitize(Settings& a_settings);

	/** @brief Draws the gate's controls, disabled when it is not installed. */
	void DrawSettings(Settings& a_settings);

	/** @brief True once the gate is installed, which needs a runtime whose per-frame dynamic light call was verified. */
	[[nodiscard]] bool IsSupported();

	/**
	 * @brief Replaces the per-frame dynamic light enable call so unchanged lights skip their attach walk.
	 * @param a_refreshFrames Current refresh interval of the lighting that owns the session; 0 walks every light.
	 */
	void Install(std::uint32_t (*a_refreshFrames)());

	/** @brief Drops every tracked light so each is walked on its next visit; call when the scene is torn down and light addresses may be reused. */
	void ResetTracking();

	/** @brief Whether the audit also lists every non-shadow light's rooms, portals and position. Runtime only, never saved. */
	[[nodiscard]] bool GetAuditDetail();
	void SetAuditDetail(bool a_enabled);

	/** @brief Walk and skip totals since launch plus digests of each light's rooms, portals and attached geometry, merged into the diagnostics of the lighting that owns the session. */
	json GetDiagnostics();
}
