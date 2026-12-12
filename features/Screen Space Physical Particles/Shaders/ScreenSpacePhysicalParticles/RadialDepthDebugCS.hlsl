#include "Common/Math.hlsli"

Texture2DArray<float> RadialDepth : register(t0);
RWTexture2D<float4> Output : register(u0);

cbuffer Debug : register(b0)
{
	float MaximumDistance;
	float3 DebugPadding;
};

bool CrossTileToFace(uint2 tile, out uint face)
{
	face = 0u;
	if (tile.y == 0u && tile.x == 1u) {
		face = 2u;
		return true;
	}
	if (tile.y == 1u && tile.x == 0u) {
		face = 1u;
		return true;
	}
	if (tile.y == 1u && tile.x == 1u) {
		face = 4u;
		return true;
	}
	if (tile.y == 1u && tile.x == 2u) {
		face = 0u;
		return true;
	}
	if (tile.y == 1u && tile.x == 3u) {
		face = 5u;
		return true;
	}
	if (tile.y == 2u && tile.x == 1u) {
		face = 3u;
		return true;
	}
	return false;
}

[numthreads(8, 8, 1)] void Main(uint3 dispatchID : SV_DispatchThreadID) {
	uint outputWidth, outputHeight;
	Output.GetDimensions(outputWidth, outputHeight);
	if (dispatchID.x >= outputWidth || dispatchID.y >= outputHeight)
		return;

	uint faceWidth = outputWidth / 4u;
	uint faceHeight = outputHeight / 3u;
	uint2 tile = uint2(dispatchID.x / faceWidth, dispatchID.y / faceHeight);
	uint face;
	if (!CrossTileToFace(tile, face)) {
		Output[dispatchID.xy] = float4(0.0f, 0.0f, 0.0f, 1.0f);
		return;
	}

	uint sourceWidth, sourceHeight, sourceLayers;
	RadialDepth.GetDimensions(sourceWidth, sourceHeight, sourceLayers);
	uint2 tilePixel = uint2(dispatchID.x % faceWidth, dispatchID.y % faceHeight);
	uint2 sourcePixel = min(
		uint2(
			(float2(tilePixel) + 0.5f) /
			float2(faceWidth, faceHeight) * float2(sourceWidth, sourceHeight)),
		uint2(sourceWidth - 1u, sourceHeight - 1u));
	float distance = RadialDepth.Load(int4(sourcePixel, face, 0));
	if (!isfinite(distance) || distance <= 0.0f || distance > MaximumDistance) {
		Output[dispatchID.xy] = float4(0.0f, 0.0f, 0.0f, 1.0f);
		return;
	}

	float normalized = log2(1.0f + distance) /
	                   max(log2(1.0f + MaximumDistance), EPSILON_DEPTH_RANGE_DIVISION);
	float value = 1.0f - saturate(normalized);
	Output[dispatchID.xy] = float4(value.xxx, 1.0f);
}
