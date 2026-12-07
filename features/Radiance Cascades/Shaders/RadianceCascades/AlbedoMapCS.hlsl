// Albedo map update: each cell keeps a running average of the albedo the screen has shown inside it,
// so off-screen light bounces from the colour of the ground actually there (snow, rock, grass) and it
// stays put as the camera turns away. Confidence grows with the weight seen; readers (Terrain.hlsli)
// fill the rest of a cell from the screen-wide average, which this pass smooths in row kAlbedoCells.
// The map is toroidal around the camera: a texel that now stands for another world cell starts over.

#include "RadianceCascades/Common.hlsli"

Texture2D<float4> PrevMap : register(t0);
Texture2D<uint> Splat : register(t1);
Texture2D<float4> GroundAlbedo : register(t2);  // screen-wide average at mip GroundAlbedoMip (PrepCS)

RWTexture2D<float4> OutMap : register(u0);  // rgb: average albedo x a, a: confidence

static const float kFullWeight = 4.0;      // splat weight (about four sky-facing pixels) at which a frame counts fully
static const float kBlend = 0.05;          // share of a cell's average a fully seen frame replaces
static const float kConfidenceGain = 0.1;  // confidence a fully seen frame adds
static const float kScreenBlend = 0.03;    // share of the screen-wide average replaced per frame

int2 TexelCell(int2 texel, int2 origin)
{
	return origin + AlbedoTexel(texel - origin);
}

[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID) {
	const bool reset = any(abs(AlbedoOrigin - AlbedoPrevOrigin) >= kAlbedoCells);
	if (dtid.y == (uint)kAlbedoCells) {
		if (dtid.x != 0)
			return;
		float4 screen = reset ? 0 : PrevMap[int2(0, kAlbedoCells)];
		const float4 ground = GroundAlbedo.Load(int3(0, 0, GroundAlbedoMip));
		if (ground.a > 1e-4) {
			const float3 frame = ground.rgb / ground.a;
			screen = float4(screen.a > 0 ? lerp(screen.rgb, frame, kScreenBlend) : frame, 1.0);
		}
		OutMap[int2(0, kAlbedoCells)] = screen;
		return;
	}
	if (any(dtid.xy >= (uint)kAlbedoCells))
		return;

	const int2 texel = (int2)dtid.xy;
	float4 stored = !reset && all(TexelCell(texel, AlbedoOrigin) == TexelCell(texel, AlbedoPrevOrigin)) ? PrevMap[texel] : 0;
	const uint2 splat = uint2(texel) * uint2(4, 1);
	const uint4 sum = uint4(Splat[splat], Splat[splat + uint2(1, 0)], Splat[splat + uint2(2, 0)], Splat[splat + uint2(3, 0)]);
	[branch] if (sum.w > 0)
	{
		const float3 frame = (float3)sum.rgb / (float)sum.w;
		const float seen = saturate(sum.w / (kFullWeight * kAlbedoSplatScale));
		const bool known = stored.a > 1e-4;
		const float3 average = known ? lerp(stored.rgb / stored.a, frame, kBlend * seen) : frame;
		const float confidence = saturate(stored.a + kConfidenceGain * seen);
		stored = float4(average * confidence, confidence);
	}
	OutMap[texel] = stored;
}
