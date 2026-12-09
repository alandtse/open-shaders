#pragma once

#include <cstdint>

/** @brief Tracks whether the cubemap faces captured so far all belong to the current sky. */
struct CloudCaptureWindow
{
	static constexpr uint32_t kNeverCaptured = UINT32_MAX;

	/** @brief Frames needed to redraw every face once. */
	uint32_t framesPerCube = 6;
	/** @brief Longest gap in captures that still counts as the same sky. */
	uint32_t maxGapFrames = framesPerCube;

	uint32_t lastCaptureFrame = kNeverCaptured;
	/** @brief First frame of the current unbroken run of captures. */
	uint32_t resumeFrame = kNeverCaptured;

	/** @brief Records a face capture; the first one, or one after a gap longer than maxGapFrames, restarts the run. */
	void Record(uint32_t frame)
	{
		if (lastCaptureFrame == kNeverCaptured || frame - lastCaptureFrame > maxGapFrames)
			resumeFrame = frame;
		lastCaptureFrame = frame;
	}

	/** @brief True while the last capture is at most maxGapFrames old and a full cube was redrawn since the run began. */
	bool IsCurrent(uint32_t frame) const
	{
		return lastCaptureFrame != kNeverCaptured && frame - lastCaptureFrame <= maxGapFrames &&
		       frame - resumeFrame >= framesPerCube;
	}
};
