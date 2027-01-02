#ifndef DYNAMIC_CUBEMAPS_CAPTURE_COMMON_HLSLI
#define DYNAMIC_CUBEMAPS_CAPTURE_COMMON_HLSLI

#include "Common/Color.hlsli"
#include "Common/ExtendedHorizon.hlsli"
#include "Common/FrameBuffer.hlsli"
#include "Common/PreExposure.hlsli"
#include "Common/ReverseZ.hlsli"
#include "Common/SharedData.hlsli"
#include "Common/VR.hlsli"
#include "DynamicCubemaps/CubemapCommon.hlsli"

RWTexture2DArray<float4> DynamicCubemap : register(u0);
RWTexture2DArray<float4> DynamicCubemapRaw : register(u1);
RWTexture2DArray<float4> DynamicCubemapPosition : register(u2);

struct CaptureLightingState
{
	float ReferenceLuminance;
	uint PendingResetMask;
	uint Reset;
	uint Initialized;
};

RWStructuredBuffer<CaptureLightingState> LightingState : register(u3);

Texture2D<float> DepthTexture : register(t0);
Texture2D<float4> ColorTexture : register(t1);

cbuffer UpdateData : register(b0)
{
	float3 CameraPreviousPosAdjust2;
	uint CaptureIndex;
	float CaptureDeltaTime;
	uint ResetCapture;
	uint2 UpdatePadding;
}

static const float CaptureHistoryLifetime = 30.0;
static const float CaptureColorWeight = 0.2;
static const float MaxCaptureColor = 65504.0;

float GetCaptureTime()
{
	return floor(fmod(SharedData::Timer, 64.0) * 16.0) / 16.0;
}

bool CaptureHistoryExpired(float lastSeen)
{
	return CaptureDeltaTime >= CaptureHistoryLifetime || fmod(GetCaptureTime() - lastSeen + 64.0, 64.0) >= CaptureHistoryLifetime;
}

float3 GetSamplingVector(uint3 texel)
{
	uint width, height, faces;
	DynamicCubemap.GetDimensions(width, height, faces);
	return GetCubemapSamplingVector(texel, float2(width, height));
}

bool CaptureGeometryMatches(float3 previousPosition, float3 position);

float3 GetCapturePosition(float2 uv, float depth)
{
	float4 positionCS = mul(FrameBuffer::CameraViewProjInverse[0], float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), depth, 1.0));
	return positionCS.xyz / positionCS.w * 0.001;
}

/** @brief Last pixel a capture may read: inside the rendered area, and in VR inside the left eye's half. */
int2 GetLastCaptureTexel()
{
	uint width, height;
	DepthTexture.GetDimensions(width, height);
	return int2(Stereo::ConvertToStereoUV(FrameBuffer::DynamicResolutionParams1.xy, 0) * float2(width, height) - 1.0);
}

float3 LoadCaptureColor(int3 sampleTexel)
{
	return Color::SceneGammaToLinear(PreExposure::Decode(ColorTexture.Load(sampleTexel).rgb));
}

/** @brief True for depths a capture never takes: the player's own hands and weapon and, where it is left out, the sky. */
bool IsExcludedCaptureDepth(float depth, bool excludeSky)
{
	// The moon mask writes just inside the far plane and must still count as sky.
	return (excludeSky && FrameBuffer::ToStandardDepth(depth) > ExtendedHorizon::SkyDepthThreshold) || SharedData::GetScreenDepth(depth) <= 16.5;
}

bool SampleCapture(uint3 texel, bool hasHistory, float3 historyPosition, out float3 position, out float3 color, out float2 uv, out int3 sampleTexel)
{
	sampleTexel = 0;
	position = 0.0;
	color = 0.0;
	float3 viewDirection = FrameBuffer::WorldToView(-GetSamplingVector(texel), false);
	uv = FrameBuffer::ViewToUV(viewDirection, false);
	if (viewDirection.z >= 0.0 || !all(isfinite(uv)) || FrameBuffer::IsOutsideFrame(uv))
		return false;

	float2 sampleUV = Stereo::ConvertToStereoUV(FrameBuffer::GetDynamicResolutionAdjustedScreenPosition(uv), 0);
	uint width, height;
	DepthTexture.GetDimensions(width, height);
	// Filtered depth across an edge reconstructs a point on neither surface
	const int2 lastTexel = GetLastCaptureTexel();
	const int2 centerTexel = min(int2(sampleUV * float2(width, height)), lastTexel);
	sampleTexel = int3(centerTexel, 0);
#if defined(REFLECTIONS)
	bool excludeSky = SharedData::PostWaterComposite && SharedData::physSkyData.enabled;
#else
	bool excludeSky = true;
#endif
	float depth = DepthTexture.Load(sampleTexel);
	position = GetCapturePosition(uv, depth);
	// The projection jitter carries edges across the sample. Following it to the other surface discards the history every frame
	[branch] if (hasHistory && !CaptureGeometryMatches(historyPosition, position))
	{
		int nearestOffset = 3;
		[loop] for (int y = -1; y <= 1; y++)
		{
			[loop] for (int x = -1; x <= 1; x++)
			{
				const int offset = x * x + y * y;
				if (offset == 0 || offset >= nearestOffset)
					continue;
				const int3 neighbour = int3(clamp(centerTexel + int2(x, y), 0, lastTexel), 0);
				const float neighbourDepth = DepthTexture.Load(neighbour);
				const float3 neighbourPosition = GetCapturePosition(uv, neighbourDepth);
				if (!IsExcludedCaptureDepth(neighbourDepth, excludeSky) && CaptureGeometryMatches(historyPosition, neighbourPosition)) {
					depth = neighbourDepth;
					position = neighbourPosition;
					sampleTexel = neighbour;
					nearestOffset = offset;
				}
			}
		}
	}
	if (IsExcludedCaptureDepth(depth, excludeSky))
		return false;

	color = LoadCaptureColor(sampleTexel);
	if (!all(isfinite(position)) || !all(isfinite(color)))
		return false;
	color = clamp(color, 0.0, MaxCaptureColor);
	return true;
}

float3 AdjustCapturePosition(float3 position)
{
	return position + (CameraPreviousPosAdjust2 - FrameBuffer::CameraPosAdjust[0].xyz) * 0.001;
}

bool CaptureGeometryMatches(float3 previousPosition, float3 position)
{
	return length(previousPosition - position) <= max(0.032, length(position) * 0.03);
}

/** @brief Bounds a surface's old color by the pixels round its sample, so a change of light is not held back by the blend. */
float3 ClampToCaptureRange(float3 history, float3 color, int3 sampleTexel)
{
	float3 low = color;
	float3 high = color;
	const int2 lastTexel = GetLastCaptureTexel();
	[loop] for (int y = -1; y <= 1; y++)
	{
		[loop] for (int x = -1; x <= 1; x++)
		{
			const float3 neighbourColor = LoadCaptureColor(int3(clamp(sampleTexel.xy + int2(x, y), 0, lastTexel), 0));
			if (!all(isfinite(neighbourColor)))
				continue;
			low = min(low, neighbourColor);
			high = max(high, neighbourColor);
		}
	}
	return clamp(history, max(low, 0.0), min(high, MaxCaptureColor));
}

#endif
