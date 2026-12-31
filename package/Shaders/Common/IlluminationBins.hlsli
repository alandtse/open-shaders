#ifndef ILLUMINATION_BINS_HLSLI
#define ILLUMINATION_BINS_HLSLI
#include "Common/NativeClusterLayout.hlsli"

#ifdef __cplusplus
namespace DX12Native
{
#	define BIN_CONST inline constexpr uint32_t
#else
#	define BIN_CONST static const uint
#endif
	BIN_CONST kCoarseClusters = 2u;
BIN_CONST kPatchedClusters = 3u;
BIN_CONST kPatchOffset = 1u + (kClusterLightLimit + 31u) / 32u;
	BIN_CONST kBinSide = 8u;
	BIN_CONST kBinWordBits = 32u;
	BIN_CONST kBinHeader = 8u;
	BIN_CONST kBinStride = 2u + kClusterLightLimit / kBinWordBits;
#undef BIN_CONST
#ifdef __cplusplus
}
#else
ByteAddressBuffer CoarseLamps : register(t10);

// A moved light is visited once via the supplement, never its stale grid index.
uint ExtraLampCount() { return CoarseLamps.Load(0); }
uint ExtraLamp(uint i) { return CoarseLamps.Load(4 * (kPatchOffset + i)); }
bool ReplacedLamp(uint index)
{
	return (CoarseLamps.Load(4 * (1 + index / kBinWordBits)) & (1u << (index % kBinWordBits))) != 0;
}

struct LampBins
{
	uint count, base, words, mask, offset;
};

LampBins FindLampBins(float3 world)
{
	LampBins bins = (LampBins)0;
	const float3 origin = asfloat(CoarseLamps.Load3(0));
	const float3 inverse = asfloat(CoarseLamps.Load3(16));
	const float3 tile = floor((world - origin) * inverse);
	if (any(tile < 0) || any(tile >= kBinSide) || !all(isfinite(tile)))
		return bins;
	const uint3 cell = uint3(tile);
	const uint index = cell.x + kBinSide * (cell.y + kBinSide * cell.z);
	const uint address = (kBinHeader + index * kBinStride) * 4;
	const uint2 header = CoarseLamps.Load2(address);
	bins.base = address + 8;
	bins.count = header.x;
	bins.words = header.y;
	return bins;
}

uint NextLamp(inout LampBins bins)
{
	if (!bins.mask) {
		const uint word = firstbitlow(bins.words);
		bins.words &= bins.words - 1;
		bins.offset = word * kBinWordBits;
		bins.mask = CoarseLamps.Load(bins.base + 4 * word);
	}
	const uint bit = firstbitlow(bins.mask);
	bins.mask &= bins.mask - 1;
	return bins.offset + bit;
}
#endif
#endif
