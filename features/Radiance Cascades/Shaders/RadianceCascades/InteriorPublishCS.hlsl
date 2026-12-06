// Interior layer, step 4: copy the probe records into six float 3D textures, one per ambient-cube
// face, so the resolve can filter them in hardware with a wrapping sampler (the clipmap is toroidal).

#include "RadianceCascades/Common.hlsli"
#include "RadianceCascades/Interior.hlsli"

StructuredBuffer<ProbeRecord> Probes : register(t0);

RWTexture3D<float3> FacePX : register(u0);
RWTexture3D<float3> FaceNX : register(u1);
RWTexture3D<float3> FacePY : register(u2);
RWTexture3D<float3> FaceNY : register(u3);
RWTexture3D<float3> FacePZ : register(u4);
RWTexture3D<float3> FaceNZ : register(u5);

float3 Face(ProbeRecord r, uint f)
{
	uint words[12] = { r.a.x, r.a.y, r.a.z, r.a.w, r.b.x, r.b.y, r.b.z, r.b.w, r.c.x, r.c.y, r.c.z, r.c.w };
	float3 c;
	[unroll] for (uint k = 0; k < 3; ++k)
	{
		uint h = f * 3 + k;
		uint w = words[h >> 1];
		c[k] = f16tof32((h & 1) ? (w >> 16) : (w & 0xFFFF));
	}
	return c;
}

[numthreads(4, 4, 4)] void main(uint3 dtid : SV_DispatchThreadID) {
	if (any(dtid >= kProbeDim))
		return;
	const ProbeRecord r = Probes[ClipmapLinear(dtid)];
	// A record from another world position (not yet updated after a scroll) reads as dark, not stale.
	const int3 base = InteriorBase;
	const int3 wi = ClipmapWorldIndex(dtid, base);
	const float valid = r.tag == PackWorldIndex(wi) ? 1.0 : 0.0;
	FacePX[dtid] = Face(r, 0) * valid;
	FaceNX[dtid] = Face(r, 1) * valid;
	FacePY[dtid] = Face(r, 2) * valid;
	FaceNY[dtid] = Face(r, 3) * valid;
	FacePZ[dtid] = Face(r, 4) * valid;
	FaceNZ[dtid] = Face(r, 5) * valid;
}
