#include "CameraFrameSource.h"

#include "Utils/Game.h"

namespace UpscalingCamera
{
	CameraFrame GetCameraFrame(uint32_t a_eyeIndex)
	{
		const auto readTableEntry = [](auto& a_entry) {
			const auto& view = *a_entry.GetViewData();
			const auto& runtime = *a_entry.GetFlatRuntimeData();
			return FromCameraTable(view.viewMat, view.viewProjMatrixUnjittered, view.previousViewProjMatrixUnjittered,
				float3(runtime.posAdjust.x, runtime.posAdjust.y, runtime.posAdjust.z),
				float3(runtime.previousPosAdjust.x, runtime.previousPosAdjust.y, runtime.previousPosAdjust.z));
		};
		const auto readCache = [a_eyeIndex] {
			const auto& frameBuffer = globals::game::frameBufferCached;
			const auto& cameraPosition = frameBuffer.GetCameraPosAdjust(a_eyeIndex);
			const auto& previousCameraPosition = frameBuffer.GetCameraPreviousPosAdjust(a_eyeIndex);
			return FromConstantBuffer(frameBuffer.GetCameraViewInverse(a_eyeIndex), frameBuffer.GetCameraViewProjUnjittered(a_eyeIndex),
				frameBuffer.GetCameraPreviousViewProjUnjittered(a_eyeIndex), float3(cameraPosition.x, cameraPosition.y, cameraPosition.z),
				float3(previousCameraPosition.x, previousCameraPosition.y, previousCameraPosition.z));
		};
		// The per-frame camera cache holds whichever camera uploaded last, often the first-person camera, which breaks frame generation's background reprojection.
		return SelectCameraFrame(globals::game::isVR, Util::FindWorldCameraEntry, readTableEntry, readCache);
	}
}
