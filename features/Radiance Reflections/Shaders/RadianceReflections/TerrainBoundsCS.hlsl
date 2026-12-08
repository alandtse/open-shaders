// Conservative maximum of each 16x16 bilinear heightfield tile, including the shared border.
// One cooperative group per tile; each texel is read once, except the halo on tile boundaries.
Texture2D<float> Heights : register(t0);
RWTexture2D<float> Bounds : register(u0);
groupshared float tileMax[256];
[numthreads(16, 16, 1)] void main(uint3 group : SV_GroupID, uint3 local : SV_GroupThreadID, uint lane : SV_GroupIndex) {
	uint w, h;
	Heights.GetDimensions(w, h);
	uint2 p = group.xy * 16u + local.xy;
	uint2 last = uint2(w, h) - 1;
	float upper = Heights.Load(int3(min(p, last), 0));
	if (local.x == 15)
		upper = max(upper, Heights.Load(int3(min(p + uint2(1, 0), last), 0)));
	if (local.y == 15)
		upper = max(upper, Heights.Load(int3(min(p + uint2(0, 1), last), 0)));
	if (local.x == 15 && local.y == 15)
		upper = max(upper, Heights.Load(int3(min(p + 1, last), 0)));
	tileMax[lane] = upper;
	GroupMemoryBarrierWithGroupSync();
	[unroll] for (uint stride = 128; stride > 0; stride >>= 1)
	{
		if (lane < stride)
			tileMax[lane] = max(tileMax[lane], tileMax[lane + stride]);
		GroupMemoryBarrierWithGroupSync();
	}
	if (lane == 0)
		Bounds[group.xy] = tileMax[0];
}
