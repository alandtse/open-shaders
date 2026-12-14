#include "ScreenSpacePhysicalParticles/HeightFieldCollision.hlsli"

// Mirrors OrthographicHeightUpdate; rectangles store min XY, max XY.
cbuffer HeightUpdateConstants : register(b1)
{
	int2 ScrollDelta;
	uint UpdateDimension;
	uint DirtyRegionCount;
	int4 DirtyRectangles[2];
	uint PreserveHeights;
	uint3 UpdatePadding;
};

#if defined(GSHADER)
struct Vertex
{
	float4 Position: SV_POSITION;
	float WorldZ: TEXCOORD0;
};
struct ClippedVertex
{
	float4 Position: SV_POSITION;
	float WorldZ: TEXCOORD0;
	float4 Clip: SV_ClipDistance0;
};

[maxvertexcount(6)] void Main(triangle Vertex vertices[3], inout TriangleStream<ClippedVertex> output) {
	float2 pixels[3];
	[unroll] for (uint v = 0; v < 3; ++v)
		pixels[v] = (vertices[v].Position.xy * float2(0.5f, -0.5f) + 0.5f) * UpdateDimension;
	float2 low = min(pixels[0], min(pixels[1], pixels[2]));
	float2 high = max(pixels[0], max(pixels[1], pixels[2]));
	for (uint r = 0; r < DirtyRegionCount; ++r) {
		if (any(high < DirtyRectangles[r].xy) || any(low > DirtyRectangles[r].zw))
			continue;
		[unroll] for (uint i = 0; i < 3; ++i)
		{
			ClippedVertex vertex;
			vertex.Position = vertices[i].Position;
			vertex.WorldZ = vertices[i].WorldZ;
			vertex.Clip = float4(pixels[i] - DirtyRectangles[r].xy, DirtyRectangles[r].zw - pixels[i]);
			output.Append(vertex);
		}
		output.RestartStrip();
	}
}
#else
Texture2D<float> OldGround : register(t0);
Texture2D<float> OldOverhead : register(t1);
Texture2D<float> OldTerrain : register(t2);
RWTexture2D<float> Ground : register(u0);
RWTexture2D<float> Overhead : register(u1);
RWTexture2D<float> Terrain : register(u2);

[numthreads(8, 8, 1)] void ScrollMain(uint3 id : SV_DispatchThreadID) {
	if (any(id.xy >= UpdateDimension))
		return;
	int2 source = int2(id.xy) + ScrollDelta.xy;
	bool reuse = all(source >= 0) && all(source < (int)UpdateDimension);
	float ground = SSPP_ORTHOGRAPHIC_MISSING_HEIGHT, overhead = SSPP_ORTHOGRAPHIC_MISSING_HEIGHT, terrain = SSPP_ORTHOGRAPHIC_MISSING_HEIGHT;
	if (reuse) {
		ground = OldGround.Load(int3(source, 0));
		overhead = OldOverhead.Load(int3(source, 0));
		terrain = OldTerrain.Load(int3(source, 0));
	}
	Ground[id.xy] = ground;
	Overhead[id.xy] = overhead;
	Terrain[id.xy] = terrain;
}

#endif
