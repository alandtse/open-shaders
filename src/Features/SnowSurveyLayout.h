#pragma once
#include <cstdint>
namespace ElevatedSnow
{
	constexpr int widthInSamples = 128;
	constexpr unsigned count = widthInSamples * widthInSamples;
	constexpr std::uint32_t maxFires = 8;
	// Mirror Outside through SnowLip in ElevatedSurvey.hlsl.
	constexpr std::uint32_t outside = 0, noRoof = 1, noLand = 2, terrainHit = 3, submerged = 4;
	constexpr std::uint32_t offScreen = 5, depthMismatch = 6, steep = 7, uncertain = 8;
	constexpr std::uint32_t notSnow = 9, snowPatch = 10, snowLip = 11;
	struct alignas(16) Params
	{
		float cx, cy, halfWidth, texel;
		float wx, wy, waterHalf, waterReady;
		float width, height, minRise, minNormal;
		float scaleX, scaleY, offsetX, offsetY;
		float range, bias, blend, accumulation;
		float minAngle, maxAngle, climateReady, depthReady;
		float albedoGate, snowGate, freshSnowReach, padding;
		float stride, albedoReady, fadeStart, fadeEnd;
		std::uint32_t fires;
		float strength, fireScale, pad;
		float spheres[maxFires][4];
	};
	struct Sample
	{
		float x, y, z;
		std::uint32_t kind;
		[[nodiscard]] bool isSnow() const { return kind == snowPatch || kind == snowLip; }
	};
	static_assert(sizeof(Params) == 272 && sizeof(Sample) == 16);
}
