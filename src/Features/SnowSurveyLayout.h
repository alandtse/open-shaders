#pragma once
#include <cstdint>
namespace ElevatedSnow
{
	constexpr int widthInSamples = 128;
	constexpr unsigned count = widthInSamples * widthInSamples;
	constexpr std::uint32_t snowPatch = 10, snowLip = 11;
	struct alignas(16) Params
	{
		float cx, cy, halfWidth, texel;
		float wx, wy, waterHalf, waterReady;
		float width, height, minRise, minNormal;
		float scaleX, scaleY, offsetX, offsetY;
		float range, bias, blend, accumulation;
		float minAngle, maxAngle, climateReady, depthReady;
		float albedoGate, snowGate, padding[2];
		float stride, albedoReady, fadeStart, fadeEnd;
		std::uint32_t fires;
		float strength, fireScale, pad;
		float spheres[8][4];
	};
	struct Sample
	{
		float x, y, z;
		std::uint32_t kind;
		[[nodiscard]] bool isSnow() const { return kind == snowPatch || kind == snowLip; }
	};
	static_assert(sizeof(Params) == 272 && sizeof(Sample) == 16);
}
