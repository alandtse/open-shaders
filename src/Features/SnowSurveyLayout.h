#pragma once
#include <cstdint>
namespace ElevatedSnow
{
	constexpr unsigned count = 128 * 128;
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
	};
	static_assert(sizeof(Params) == 272 && sizeof(Sample) == 16);
}
