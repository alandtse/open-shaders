// SPDX-License-Identifier: LGPL-3.0-or-later
// See COPYING.LESSER and API.md ("Consumer licensing").

#pragma once

#include <RE/Skyrim.h>
#include <SKSE/SKSE.h>
#include <cstdint>
#include <type_traits>

namespace CSPluginAPI
{
	// Returns an ICSInterface001 object compatible with the API shown below.
	// This should only be called after SKSE sends kMessage_PostLoad to your plugin.
	constexpr const auto CSPluginName = "CommunityShaders";
	inline constexpr uint32_t CSInterfaceMessageType = 0x43534150;  // "CSAP"
	inline constexpr unsigned int CSInterfaceRevision001 = 1;
	inline constexpr unsigned int CSInterfaceRevision002 = 2;
	inline constexpr unsigned int CSInterfaceRevision003 = 3;
	inline constexpr unsigned int CSInterfaceRevision004 = 4;
	inline constexpr unsigned int CSInterfaceRevision005 = 5;
	inline constexpr unsigned int CSInterfaceRevision = CSInterfaceRevision005;
	inline constexpr uint32_t CSWindMaximumBatchSize = 16384;
	// Guidance for VR transition controllers that hide render-scale relatches
	// behind a game fade. These constants are advisory only and do not change
	// the ABI; Community Shaders does not drive Game.FadeOutGame itself.
	inline constexpr float CSVRRenderScaleTransitionFadeOutSeconds = 1.0f;
	inline constexpr float CSVRRenderScaleTransitionBlackHoldAfterProfileSeconds = 6.0f;
	inline constexpr float CSVRRenderScaleTransitionFadeInSeconds = 1.0f;

	// A message used to fetch Community Shaders' interface.
	struct CSMessage
	{
		enum : uint32_t
		{
			kMessage_GetInterface = CSInterfaceMessageType
		};
		void* (*GetApiFunction)(unsigned int revisionNumber) = nullptr;
	};

	struct ICSInterface001;
	ICSInterface001* GetCSInterface001();

	// Shared upscaler render-scale presets for DLSS, FSR 3.1.5, and runtime FSR4.
	enum class UpscalePreset : uint32_t
	{
		// Values 0-4 are kept stable for existing compiled API users.
		kNativeAA = 0,      // Native render scale: DLAA for DLSS, Native AA for FSR/FSR4.
		kDLAA = kNativeAA,  // Legacy DLSS-specific name for the native-scale preset.
		kQuality = 1,
		kBalanced = 2,
		kPerformance = 3,
		kUltraPerformance = 4,
		kHoshipa = 5,
		kUltraQuality = 6
	};

	// Legacy type name kept for source compatibility. It is the same enum type.
	using DLSSMode = UpscalePreset;

	enum class DLSSProfile : uint32_t
	{
		kJ = 0,
		kK = 1,
		kL = 2,
		kM = 3,
		kF = 4
	};

	enum class UpscaleMethod : uint32_t
	{
		kNone = 0,
		kTAA = 1,
		kFSR = 2,
		kDLSS = 3
	};

	enum class VRUpscalingApplyBlockReason : uint32_t
	{
		kNone = 0,
		kRaceSexMenu = 1u << 0,
		kRaceSexStartupTail = 1u << 1,
		kLoadingMenu = 1u << 2,
		kRelatchPending = 1u << 3,
		kTransitionPending = 1u << 4
	};

	/** @brief ABI-stable three-component vector used for positions and wind responses. */
	struct WindVector
	{
		float x{};
		float y{};
		float z{};
	};

	/** @brief Decomposed wind velocities sampled from one published simulation frame. */
	struct WindSample
	{
		WindVector baseVelocity{};
		WindVector gustVelocity{};
		WindVector transientVelocity{};
		WindVector finalVelocity{};
		float ambientGust{};
		float transientIntensity{};
		uint64_t frameId{};
	};
	static_assert(sizeof(WindVector) == 12);
	static_assert(sizeof(WindSample) == 64);
	static_assert(std::is_standard_layout_v<WindVector>);
	static_assert(std::is_standard_layout_v<WindSample>);

	/** @brief Revision-4 visual wind plus wind eligible for an external Havok push.
	 * Native marks a transient whose triggering game event already applies a force. */
	struct WindSampleWithHavokExclusion
	{
		/** @brief Full visual sample, including native-force transients. */
		WindSample wind{};
		/** @brief Base, gust, and non-native transient response; not measured Havok velocity. */
		WindVector windExcludingHavokImpulses{};
	};
	static_assert(sizeof(WindSampleWithHavokExclusion) == 80);
	static_assert(std::is_standard_layout_v<WindSampleWithHavokExclusion>);

	/** @brief Actions with a native menu hotkey (revision 5). */
	enum class MenuAction : uint32_t
	{
		kMainMenu = 0,
		kEditor = 1,
		kPerformanceOverlay = 2,
		kEffects = 3,
		kEffects11 = 4,
		kEffects11Editor = 5
	};

	/** @brief Last applied state of a window or effect toggle. */
	enum class MenuActionState : uint32_t
	{
		kUnavailable = 0,
		kInactive = 1,
		kActive = 2
	};

	// This object provides access to Community Shaders' mod support API.
	struct ICSInterface001
	{
		// ABI note: keep virtual methods append-only. Inserting new virtuals before
		// existing entries changes vtable slots for already-compiled consumers.
		virtual unsigned int getBuildNumber() = 0;

		// SSS here means Screen Space Shadows.
		virtual bool GetSSSEnabled() = 0;
		virtual void SetSSSEnabled(bool enabled) = 0;

		virtual bool GetSSGIEnabled() = 0;
		virtual void SetSSGIEnabled(bool enabled) = 0;

		virtual bool GetVolumetricLightingExteriorEnabled() = 0;
		virtual void SetVolumetricLightingExteriorEnabled(bool enabled) = 0;

		// Controls the shared DLSS/FSR/FSR4 upscaler preset.
		virtual UpscalePreset GetUpscalePreset() = 0;
		virtual void SetUpscalePreset(UpscalePreset preset) = 0;

		virtual bool GetLightLimitFixContactShadowsEnabled() = 0;
		virtual void SetLightLimitFixContactShadowsEnabled(bool enabled) = 0;

		// DLSS profile selection only. This does not affect FSR 3.1.5 or FSR4.
		virtual DLSSProfile GetDLSSProfile() = 0;
		virtual void SetDLSSProfile(DLSSProfile profile) = 0;

		// VR only. Legacy compatibility names for Community Shaders' Render Scale Mode request.
		// Runtime activation can require a render-target relatch during a loading transition.
		virtual bool GetRenderAtUpscaleResEnabled() = 0;
		virtual void SetRenderAtUpscaleResEnabled(bool enabled) = 0;
		virtual bool GetRenderAtUpscaleResActive() = 0;

		// Legacy convenience for interior/exterior transition controllers. On
		// DLSS-capable systems this stages DLSS, render-scale path, shared
		// preset, and DLSS profile together. FSR-specific callers should use
		// SetVRUpscalingTransitionProfileForMethod in revision 2.
		virtual void SetVRUpscalingTransitionProfile(bool renderScaleModeEnabled, UpscalePreset preset, DLSSProfile profile) = 0;

		// Revision 2. Explicit upscaler method control for callers that must
		// distinguish DLSS from FSR/FSR4 instead of relying on current CS settings.
		virtual UpscaleMethod GetUpscaleMethod() = 0;
		virtual void SetUpscaleMethod(UpscaleMethod method) = 0;
		virtual void SetVRUpscalingTransitionProfileForMethod(UpscaleMethod method, bool renderScaleModeEnabled, UpscalePreset preset, DLSSProfile profile) = 0;

		// Revision 3. External transition controllers should query this before
		// applying VR upscaling profiles. Non-zero block reasons mean the caller
		// should buffer its latest desired profile and try again later.
		virtual uint32_t GetVRUpscalingApplyBlockReasons() = 0;
		virtual bool IsVRUpscalingProfileApplyAllowed() = 0;

		/**
		 * @brief Samples one immutable render-thread wind snapshot.
		 *
		 * Positions use Skyrim world-space units. Velocity vectors encode direction and
		 * normalized response magnitude rather than calibrated world units per second.
		 * Safe to call from any thread.
		 */
		virtual bool SampleWind(const WindVector* positions, WindSample* samples, uint32_t count) = 0;

		/** @brief Samples full visual wind and wind excluding native-force transients from one frame. */
		virtual bool SampleWindExcludingHavokImpulses(const WindVector* positions, WindSampleWithHavokExclusion* samples, uint32_t count) = 0;

		/** @brief Returns the most recent render-frame state, or unavailable before the action is ready. */
		virtual MenuActionState GetMenuActionState(MenuAction action) = 0;

		/** @brief Queues open/close or enable/disable; true means queued, not that a UI guard allowed it. */
		virtual bool SetMenuActionActive(MenuAction action, bool active) = 0;

		/** @brief Reports whether this session allows the native binding to fire, not whether a key is assigned. */
		virtual bool IsMenuHotkeyEnabled(MenuAction action) = 0;

		/** @brief Allows or suppresses a native binding for this session without changing the saved keys. */
		virtual bool SetMenuHotkeyEnabled(MenuAction action, bool enabled) = 0;
	};
}  // namespace CSPluginAPI

extern CSPluginAPI::ICSInterface001* g_CSInterface;
