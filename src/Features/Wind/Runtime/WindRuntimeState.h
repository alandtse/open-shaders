#pragma once

#include "Buffer.h"

#include <cstdint>

enum class WindFieldDebugView : uint32_t
{
	Blended,
	Current,
	Previous,
	Both,
	Comparison,
	Spring,
	TransientImpulses
};

struct RuntimeWindTest
{
	bool enabled = false;
	float speed = 1.0f;
	float gustScale = 2048.0f;
	float gustAmplitude = 0.35f;
	float gustAdvectionMultiplier = 1.0f;
};

/** @brief Offset the snow and rain emitters have been pushed by, per emitter type (0 snow, 1 rain), x and y. */
struct PrecipitationDriftState
{
	uint32_t lastFrame[2]{ UINT32_MAX, UINT32_MAX };
	double lastTime[2]{ -1.0, -1.0 };
	double step[2][2]{};
	double extra[2][2]{};
	// Once an offset has built up it stays applied when the push turns off, so the snow and rain pattern does not jump.
	bool hasOffset = false;
};

struct WindRuntimeState
{
	bool visualizeWindField = false;
	bool windFieldUseRealSpeed = true;
	bool windFieldUseRealDirection = true;
	float windFieldOverrideSpeed = 1.0f;
	float windFieldPendingDirectionDegrees = 0.0f;
	float windFieldAppliedDirectionDegrees = 0.0f;
	WindFieldDebugView windFieldDebugView = WindFieldDebugView::Blended;
	RuntimeWindTest treeWindTest;
	PrecipitationDriftState precipitationDrift;
};

struct alignas(16) WindPerFrameData
{
	uint32_t windFieldDebugEnabled;
	uint32_t windFieldDebugView;
	float2 padding;
};

STATIC_ASSERT_ALIGNAS_16(WindPerFrameData);
static_assert(sizeof(WindPerFrameData) == 16);
