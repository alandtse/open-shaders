#include "RadianceCascades/Common.hlsli"

Texture2D<uint> Packed : register(t0);
Texture2D<unorm float> Occlusion : register(t1);
Texture2D<float2> History : register(t2);
Texture2D<float2> MotionVectors : register(t3);

RWTexture2D<float2> OutOcclusionDepth : register(u0);

static const float kMaxStoredDepth = 65000.0;

[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID) {
	if (any(dtid.xy >= FullSize))
		return;

	const float viewZ = asfloat(Packed[dtid.xy]);
	if (viewZ == 0.0) {
		OutOcclusionDepth[dtid.xy] = float2(1, 0);
		return;
	}

	const float current = Occlusion[dtid.xy];
	float lowest = current;
	float highest = current;
	[unroll] for (int dy = -1; dy <= 1; ++dy)
		[unroll] for (int dx = -1; dx <= 1; ++dx)
		{
			const int2 tap = (int2)dtid.xy + int2(dx, dy);
			if (all((uint2)tap < FullSize) && Packed[tap] != 0u) {
				const float neighbour = Occlusion[tap];
				lowest = min(lowest, neighbour);
				highest = max(highest, neighbour);
			}
		}

	const float2 uv = (dtid.xy + 0.5) / (float2)FullSize;
	const float2 prevUV = uv + MotionVectors[dtid.xy];
	float history = 0;
	float confidence = 0;
	[branch] if (DetailAOHistory > 0 && all(prevUV >= 0) && all(prevUV <= 1))
	{
		const float3 P = float3((NDCToViewMul * uv + NDCToViewAdd) * viewZ, viewZ);
		const float3 prevWS = FrameBuffer::ViewToWorld(P) + FrameBuffer::CameraPosAdjust[0].xyz - FrameBuffer::CameraPreviousPosAdjust[0].xyz;
		const float stillZ = min(mul(FrameBuffer::CameraPreviousViewProjUnjittered[0], float4(prevWS, 1)).w, kMaxStoredDepth);
		const float storedZ = min(viewZ, kMaxStoredDepth);
		const float tolerance = max(storedZ * 0.05, 1.0);
		const float2 prevPos = prevUV * FullSize - 0.5;
		const int2 base = (int2)floor(prevPos);
		const float2 f = prevPos - base;
		[unroll] for (uint k = 0; k < 4; ++k)
		{
			const int2 tap = base + int2(k & 1, k >> 1);
			const float2 previous = History[tap];
			const float change = min(abs(previous.y - storedZ), abs(previous.y - stillZ));
			float w = ((k & 1) ? f.x : 1 - f.x) * ((k >> 1) ? f.y : 1 - f.y);
			w *= saturate(1.0 - change / tolerance);
			w = all((uint2)tap < FullSize) && previous.y > 0 ? w : 0.0;
			history += w * previous.x;
			confidence += w;
		}
	}

	float result = current;
	if (confidence > 1e-3)
		result = lerp(current, clamp(history / confidence, lowest, highest), DetailAOHistory * saturate(confidence * 2.0));
	OutOcclusionDepth[dtid.xy] = float2(result, min(viewZ, kMaxStoredDepth));
}
