#ifndef OCTAHEDRAL_NORMAL_HLSLI
#define OCTAHEDRAL_NORMAL_HLSLI

namespace OctahedralNormal
{
	/** @brief Folds a unit vector into two numbers in [-1, 1]. */
	float2 Encode(float3 n)
	{
		n.xy /= abs(n.x) + abs(n.y) + abs(n.z);
		return n.z >= 0 ? n.xy : (1 - abs(n.yx)) * select(n.xy >= 0, 1.0f, -1.0f);
	}

	float3 Decode(float2 e)
	{
		float3 n = float3(e, 1 - abs(e.x) - abs(e.y));
		const float t = saturate(-n.z);
		n.xy += select(n.xy >= 0, -t, t);
		return normalize(n);
	}
}
#endif
