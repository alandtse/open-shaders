#pragma once

/**
 * @brief Keeps the VR cell-load path from clearing the unlocked sun caster lists off the render thread.
 *
 * Main::PostReloadInit can run on a job thread while shadow cull jobs append to the same lists. Forcing a
 * sun shadow update is enough, because the render thread clears the lists whenever an update is due.
 */
struct SunCasterListRaceFix : EngineFix
{
	std::string GetName() override { return "Sun Caster List Race Fix"; }

	void Install() override;

	struct Main_PostReloadInit_ForceSunShadowUpdate
	{
		static void thunk();
		static inline REL::Relocation<decltype(thunk)> func;
	};
};
