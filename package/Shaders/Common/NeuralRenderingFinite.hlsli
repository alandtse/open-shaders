#ifndef NEURAL_RENDERING_FLOAT_BITS_HLSLI
#define NEURAL_RENDERING_FLOAT_BITS_HLSLI

#include "Common/FloatBits.hlsli"

namespace NeuralRenderingFinite
{
	static const float kMaximumHalf = 65504.0;

	/** @brief Preserves source on failure and bounds accepted RGB for half-float storage. */
	float4 ResolveHalfOutput(float4 source, float3 candidate, bool valid)
	{
		return valid && all(FloatBits::IsFinite(source)) && all(FloatBits::IsFinite(candidate)) ?
		           float4(clamp(candidate, -kMaximumHalf, kMaximumHalf), source.a) :
		           source;
	}
}

#endif
