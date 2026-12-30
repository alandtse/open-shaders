#pragma once

#include "../../../package/Shaders/Common/NativeShadowRT.hlsli"

#include <algorithm>
#include <array>
#include <cmath>
#include <string_view>

#include "Utils/BootSnapshot.h"

namespace DX12Native
{
	enum class RendererMode
	{
		Off,
		RTShadows,
		RaytracedIllumination,
	};

	inline constexpr char kIlluminationDefine[] = "RAYTRACED_ILLUMINATION";

	constexpr std::string_view RendererModeName(RendererMode mode)
	{
		switch (mode) {
		case RendererMode::Off:
			return "off";
		case RendererMode::RaytracedIllumination:
			return "raytraced_illumination";
		default:
			return "rt_shadows";
		}
	}

	constexpr RendererMode PreferredRendererMode(std::string_view name)
	{
		return name == RendererModeName(RendererMode::RaytracedIllumination) ? RendererMode::RaytracedIllumination : RendererMode::RTShadows;
	}

	constexpr RendererMode ResolveRendererMode(bool enabled, RendererMode preference)
	{
		return enabled ? preference : RendererMode::Off;
	}

	struct RendererModeSettings
	{
		RendererMode mode = RendererMode::RTShadows;
	};

	inline constexpr Util::Settings::RestartTable<RendererModeSettings, 1> kRendererRestartFields{ {
		UTIL_RESTART_FIELD(RendererModeSettings, mode, "DX12 Mode"),
	} };

	/** @brief Controls which shadow sources the selected execution mode admits and its reach. */
	struct ShadowExecutionPolicy
	{
		bool authoredOnly;
		float reach;
		float proximityScale;

		/** @brief Reports whether the policy admits a shadow source with the given authored state. */
		constexpr bool AcceptsSource(bool authored) const { return !authoredOnly || authored; }
		/** @brief Reports whether an emitter is admitted for shadow tracing. */
		constexpr bool Admit(bool authored, bool spatiallyRelevant, bool dynamicallyRelevant) const
		{
			return AcceptsSource(authored) && (spatiallyRelevant || dynamicallyRelevant);
		}
	};

	/** @brief Builds the shadow execution policy for the overdrive toggle. */
	constexpr ShadowExecutionPolicy ExecutionPolicy(bool overdrive)
	{
		const float reach = overdrive ? kNativeSurfaceShadowReach : 1.0f;
		return { !overdrive, reach, 1.0f };
	}

	/** @brief Returns the static shadow reach for the overdrive toggle. */
	constexpr float StaticShadowReach(bool overdrive) { return ExecutionPolicy(overdrive).reach; }

	/** @brief Reports whether an emitter is within the proximity shadow radius. */
	inline bool ProximityShadowEligible(double distanceSquared, double radius, const ShadowExecutionPolicy& policy)
	{
		if (!std::isfinite(distanceSquared) || distanceSquared < 0.0 || !std::isfinite(radius) || radius <= 0.0)
			return false;
		const double boundary = radius * policy.proximityScale;
		return distanceSquared <= boundary * boundary;
	}

	/** @brief Reports whether a shadow emitter's influence overlaps a spatial tile. */
	inline bool ShadowInfluenceIntersectsTile(double x, double y, double radius, double tileX, double tileY, double size)
	{
		if (!(size > 0.0) || !(radius > 0.0) || !std::isfinite(x) || !std::isfinite(y) || !std::isfinite(radius))
			return false;
		const double left = tileX * size, bottom = tileY * size;
		const double dx = x - std::clamp(x, left, left + size);
		const double dy = y - std::clamp(y, bottom, bottom + size);
		return dx * dx + dy * dy <= radius * radius;
	}

	static_assert(ExecutionPolicy(false).authoredOnly);
	static_assert(!ExecutionPolicy(true).authoredOnly);
	static_assert(ExecutionPolicy(false).reach == 1.0f);
}
