#ifndef __SKYLIGHTING_ZENITH_HLSLI__
#define __SKYLIGHTING_ZENITH_HLSLI__

#include "Common/SharedData.hlsli"

namespace Skylighting
{
	// World-aligned coarse grid offset, in fine-probe cells.
	uint3 FarPhase(uint3 farDims)
	{
		const uint3 dims = max(SharedData::skylightingSettings.ArrayDims, uint3(1, 1, 1));
		const uint3 coarse = max(farDims, uint3(1, 1, 1));
		const uint3 div = max(dims / coarse, uint3(1, 1, 1));
		return all(dims % coarse == 0) ? SharedData::skylightingSettings.ArrayOrigin.xyz % div : uint3(0, 0, 0);
	}

	/** @brief Zenith coverage: open sky above, an occluder above, or outside the zenith capture. COVERAGE_UNKNOWN matches Skylighting::COVERAGE_UNKNOWN in C++. */
	const static uint COVERAGE_OPEN = 0;
	const static uint COVERAGE_COVERED = 1;
	const static uint COVERAGE_UNKNOWN = 2;

	/** @brief Projects positionMS into the top-down zenith capture; z is depth, larger is lower. */
	float3 ZenithProject(float3 positionMS)
	{
		return mul(SharedData::skylightingSettings.ZenithViewProj, float4(positionMS + SharedData::skylightingSettings.ZenithOffset, 1)).xyz;
	}

	/**
	 * @brief Looks positionMS up in the top-down zenith capture.
	 * @return False outside the capture; otherwise its depth and the depth of the topmost occluder above it.
	 */
	bool SampleZenith(Texture2D<float> zenithDepth, float3 positionMS, out float positionDepth, out float occluderDepth)
	{
		float3 positionOS = ZenithProject(positionMS);
		float2 uv = float2(positionOS.x, -positionOS.y) * 0.5 + 0.5;
		positionDepth = positionOS.z;
		occluderDepth = 0;
		if (!SharedData::skylightingSettings.ZenithValid || any(uv <= 0) || any(uv >= 1) || positionDepth <= 0 || positionDepth >= 1)
			return false;

		uint2 dims;
		zenithDepth.GetDimensions(dims.x, dims.y);
		occluderDepth = zenithDepth.Load(int3(uv * dims, 0));
		return true;
	}

	/** @brief Whether an occluder lies above positionMS in the top-down zenith capture. */
	uint GetZenithCoverage(Texture2D<float> zenithDepth, float3 positionMS)
	{
		float positionDepth, occluderDepth;
		if (!SampleZenith(zenithDepth, positionMS, positionDepth, occluderDepth))
			return COVERAGE_UNKNOWN;
		return positionDepth > occluderDepth ? COVERAGE_COVERED : COVERAGE_OPEN;
	}
}

#endif
