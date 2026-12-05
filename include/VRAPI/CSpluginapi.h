// Internal to this project; third-party mods should not vendor this file.
// See CSinterface001.h for the consumer-facing interface contract.

#pragma once

#include "VRAPI/CSinterface001.h"

class Menu;

// Build compatibility level reported by getBuildNumber().
inline constexpr unsigned int CSBuildNumber = 9;

namespace CSPluginAPI
{
	/// @brief Returns the API object for a supported revision (0 = latest), else nullptr.
	void* GetApi(unsigned int revisionNumber);

	/// @brief Handles SKSE mod messages requesting the Community Shaders API.
	void ModMessageHandler(SKSE::MessagingInterface::Message* message);

	/// @brief Applies API setter writes staged from other plugins' threads.
	/// Render thread only, once per frame, so writes land exactly like menu edits.
	void ProcessStagedSettings();

	/** @brief Updates action snapshots after the render thread has handled input. */
	void PublishMenuActionStates(Menu& menu);

	/** @brief Checks the session-only hotkey gate before dispatching native input. */
	bool IsNativeMenuHotkeyEnabled(MenuAction action);

	// This object provides access to Community Shaders' mod support API.
	struct CSInterface001 : ICSInterface001
	{
		// Must mirror ICSInterface001 virtual order exactly.
		virtual unsigned int getBuildNumber() override;

		virtual bool GetSSSEnabled() override;
		virtual void SetSSSEnabled(bool enabled) override;

		virtual bool GetSSGIEnabled() override;
		virtual void SetSSGIEnabled(bool enabled) override;

		virtual bool GetVolumetricLightingExteriorEnabled() override;
		virtual void SetVolumetricLightingExteriorEnabled(bool enabled) override;

		virtual UpscalePreset GetUpscalePreset() override;
		virtual void SetUpscalePreset(UpscalePreset preset) override;

		virtual bool GetLightLimitFixContactShadowsEnabled() override;
		virtual void SetLightLimitFixContactShadowsEnabled(bool enabled) override;

		virtual DLSSProfile GetDLSSProfile() override;
		virtual void SetDLSSProfile(DLSSProfile profile) override;

		virtual bool GetRenderAtUpscaleResEnabled() override;
		virtual void SetRenderAtUpscaleResEnabled(bool enabled) override;
		virtual bool GetRenderAtUpscaleResActive() override;
		virtual void SetVRUpscalingTransitionProfile(bool renderScaleModeEnabled, UpscalePreset preset, DLSSProfile profile) override;

		virtual UpscaleMethod GetUpscaleMethod() override;
		virtual void SetUpscaleMethod(UpscaleMethod method) override;
		virtual void SetVRUpscalingTransitionProfileForMethod(UpscaleMethod method, bool renderScaleModeEnabled, UpscalePreset preset, DLSSProfile profile) override;

		virtual uint32_t GetVRUpscalingApplyBlockReasons() override;
		virtual bool IsVRUpscalingProfileApplyAllowed() override;

		virtual bool SampleWind(const WindVector* positions, WindSample* samples, uint32_t count) override;
		virtual bool SampleWindExcludingHavokImpulses(const WindVector* positions, WindSampleWithHavokExclusion* samples, uint32_t count) override;

		MenuActionState GetMenuActionState(MenuAction action) override;
		bool SetMenuActionActive(MenuAction action, bool active) override;
		bool IsMenuHotkeyEnabled(MenuAction action) override;
		bool SetMenuHotkeyEnabled(MenuAction action, bool enabled) override;
	};
}  // namespace CSPluginAPI
