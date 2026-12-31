#pragma once

#include "Globals.h"
#include "Utils/ActorUtils.h"
#include "Utils/Game.h"
#include "Utils/WorldCamera.h"

#include <array>
#include <cstdint>

namespace ScreenSpacePhysicalParticles
{
	/** @brief Where the main world view looks from; unused eyes stay at their defaults. */
	struct MainView
	{
		std::array<RE::NiPoint3, 2> eyes{};
		std::array<RE::NiFrustumPlanes, 2> frustums{};

		/** @brief Halfway between the eyes. */
		[[nodiscard]] float3 Center() const { return Util::ToFloat3(globals::game::isVR ? (eyes[0] + eyes[1]) * 0.5F : eyes[0]); }

		/** @brief Reads the view with its frustums widened by @p a_padding units; false when there is no world camera. */
		[[nodiscard]] static bool Read(MainView& a_out, float a_padding)
		{
			// The game's current camera may already belong to another view here, such as the first-person model.
			Util::WorldCameraData view{};
			const auto* camera = RE::Main::WorldRootCamera();
			if (!camera || !Util::GetWorldCameraData(view))
				return false;
			for (std::uint32_t eye = 0; eye < Util::EyeCount(); ++eye) {
				auto transform = camera->world;
				transform.translate = a_out.eyes[eye] = view.eyes[eye].posAdjust;
				const auto& frustum = globals::game::isVR ? camera->GetVRRuntimeData().eyeFrustums[eye] : camera->GetRuntimeData2().viewFrustum;
				Util::ComputeFrustumPlanes(a_out.frustums[eye], frustum, transform, a_padding);
			}
			return true;
		}
	};
}
