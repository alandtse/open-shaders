#pragma once

namespace Util
{
	/** @brief One eye of a camera in the form State::SetCameraData uploads to PerFrame. */
	struct CameraEyeData
	{
		RE::NiPoint3 posAdjust;
		DirectX::SimpleMath::Matrix viewProj;            // Transposed like PerFrame's CameraViewProj
		DirectX::SimpleMath::Matrix viewProjUnjittered;  // Transposed like PerFrame's CameraViewProjUnjittered
	};

	/** @brief The world camera's camera-table entry, one element per eye (only the first is used outside VR). */
	struct WorldCameraData
	{
		std::array<CameraEyeData, 2> eyes;
	};

	/**
	 * @brief Reads the world camera's entry from BSGraphics::State::cameraDataCacheA.
	 *
	 * Prefers the jittered entry the scene uses, else the unjittered one.
	 * @return False when there is no world camera or the table has no entry for it.
	 */
	bool GetWorldCameraData(WorldCameraData& a_out);
}
