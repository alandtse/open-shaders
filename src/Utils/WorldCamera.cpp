#include "WorldCamera.h"

#include "Utils/Game.h"

namespace Util
{
	bool GetWorldCameraData(WorldCameraData& a_out)
	{
		auto* entry = FindWorldCameraEntry();
		if (!entry)
			return false;

		for (std::uint32_t eye = 0; eye < EyeCount(); ++eye) {
			const auto* view = entry->GetViewData(eye);
			const auto* posAdjust = entry->GetPosAdjust(eye);
			if (!view || !posAdjust)
				return false;

			// ViewData holds row-vector matrices; PerFrame stores them transposed.
			auto& out = a_out.eyes[eye];
			out.posAdjust = *posAdjust;
			out.viewProj = DirectX::SimpleMath::Matrix(view->viewProjMat).Transpose();
			out.viewProjUnjittered = DirectX::SimpleMath::Matrix(view->viewProjMatrixUnjittered).Transpose();
		}

		return true;
	}
}
