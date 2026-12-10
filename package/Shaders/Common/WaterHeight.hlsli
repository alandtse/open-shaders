#ifndef __WATER_HEIGHT_HLSLI__
#define __WATER_HEIGHT_HLSLI__

#include "Common/Math.hlsli"
#include "Common/SharedData.hlsli"

namespace WaterHeight
{
	/// True when a camera-relative position lies below the water surface of its cell.
	bool IsBelowSurface(float3 cameraRelativePosition, uint eyeIndex = 0)
	{
		const float surfaceHeight = SharedData::GetWaterData(cameraRelativePosition, eyeIndex).w;
		return surfaceHeight > WATER_HEIGHT_NO_TILE_SENTINEL && cameraRelativePosition.z < surfaceHeight;
	}
}

#endif  // __WATER_HEIGHT_HLSLI__
