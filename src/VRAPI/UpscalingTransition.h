#pragma once

#include "VRAPI/CSinterface001.h"

#include <array>

namespace CSPluginAPI::detail
{
	/** @brief Selected and effective settings captured by the render thread. */
	struct UpscalingTransitionState
	{
		bool ready{};
		bool dlssAvailable{};
		bool explicitDLSSProfile{};
		bool renderScaleRequested{};
		bool renderScaleActive{};
		UpscaleMethod requestedMethod{ UpscaleMethod::kNone };
		UpscaleMethod activeMethod{ UpscaleMethod::kNone };
		UpscalePreset requestedPreset{ UpscalePreset::kNativeAA };
		UpscalePreset activePreset{ UpscalePreset::kNativeAA };
		DLSSProfile profile{ DLSSProfile::kJ };
		std::array<bool, static_cast<uint32_t>(DLSSProfile::kM) + 1> supportedDLSSProfiles{};

		bool operator==(const UpscalingTransitionState&) const = default;
	};

	/** @brief Rejects targets requiring unsupported values or a physical render-target relatch. */
	constexpr VRUpscalingTransitionProfileDecision DecideUpscalingTransition(const UpscalingTransitionState& state,
		UpscaleMethod method, bool renderScaleEnabled, UpscalePreset preset, DLSSProfile profile)
	{
		using Decision = VRUpscalingTransitionProfileDecision;
		if (!state.ready ||
			static_cast<uint32_t>(method) > static_cast<uint32_t>(UpscaleMethod::kDLSS) ||
			static_cast<uint32_t>(preset) > static_cast<uint32_t>(UpscalePreset::kUltraPerformance) ||
			static_cast<uint32_t>(profile) > static_cast<uint32_t>(DLSSProfile::kM) ||
			(method == UpscaleMethod::kDLSS && !state.dlssAvailable) ||
			renderScaleEnabled != state.renderScaleActive)
			return Decision::kBlocked;

		if (method == UpscaleMethod::kDLSS && !state.supportedDLSSProfiles[static_cast<uint32_t>(profile)])
			return Decision::kBlocked;

		if (state.renderScaleActive && (method != state.activeMethod || preset != state.activePreset))
			return Decision::kBlocked;

		if (state.renderScaleRequested == renderScaleEnabled &&
			state.requestedMethod == method && state.activeMethod == method &&
			state.requestedPreset == preset && state.activePreset == preset &&
			(method != UpscaleMethod::kDLSS || (state.explicitDLSSProfile && state.profile == profile)))
			return Decision::kNoChange;

		return Decision::kApply;
	}

	/** @brief Publishes only stable frame snapshots; callers synchronize access with the settings queue. */
	class UpscalingTransitionSnapshot
	{
	public:
		/** @brief Requires matching consecutive frame states before advertising a live target. */
		void Publish(const UpscalingTransitionState& state)
		{
			published = state;
			published.ready = state.ready && sampled && state == previous;
			previous = state;
			sampled = true;
		}

		/** @brief Blocks queries until fresh frames have consumed a staged upscaling write. */
		void Invalidate()
		{
			published.ready = false;
			sampled = false;
		}

		/** @brief Evaluates one target against the last stable published frame state. */
		VRUpscalingTransitionProfileDecision Decide(UpscaleMethod method, bool renderScaleEnabled,
			UpscalePreset preset, DLSSProfile profile) const
		{
			return DecideUpscalingTransition(published, method, renderScaleEnabled, preset, profile);
		}

	private:
		UpscalingTransitionState published;
		UpscalingTransitionState previous;
		bool sampled{};
	};
}
