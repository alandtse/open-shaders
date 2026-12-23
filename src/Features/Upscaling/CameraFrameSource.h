#pragma once

#include "CameraReprojection.h"

namespace UpscalingCamera
{
	/**
	 * @brief The camera frame temporal upscalers and frame generation should use for one eye.
	 *
	 * Outside VR this is the world camera from the engine camera table; in VR, or when the table has no entry, the per-frame constant buffer cache.
	 */
	CameraFrame GetCameraFrame(uint32_t a_eyeIndex = 0);
}
