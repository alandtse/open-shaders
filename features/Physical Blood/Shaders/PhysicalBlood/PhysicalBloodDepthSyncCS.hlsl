#include "Common/ReverseZ.hlsli"

Texture2D<SCENE_DEPTH_FORMAT> MainDepth : register(t0);
RWTexture2D<float> SceneDepth : register(u0);
RWTexture2D<float> SceneDepth16 : register(u1);

[numthreads(16, 8, 1)] void Main(uint3 id : SV_DispatchThreadID) {
	uint width, height;
	SceneDepth.GetDimensions(width, height);
	if (any(id.xy >= uint2(width, height)))
		return;
	float depth = MainDepth.Load(int3(id.xy, 0));
	if (!FrameBuffer::IsNearerDepth(depth, SceneDepth[id.xy]))
		return;
	SceneDepth[id.xy] = depth;
	SceneDepth16[id.xy] = depth;
}
