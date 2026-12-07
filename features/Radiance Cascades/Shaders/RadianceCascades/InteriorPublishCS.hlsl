// Interior layer, step 4: copy the probe records into six float 3D textures, one per ambient-cube
// face, plus their reaches, validity and offset, so the cascades can read them per probe (the clipmap is toroidal).
// Faces are stored times validity; readers divide by the weighted validity.

#include "RadianceCascades/Common.hlsli"
#include "RadianceCascades/Interior.hlsli"

StructuredBuffer<ProbeRecord> Probes : register(t0);

RWTexture3D<float3> FacePX : register(u0);
RWTexture3D<float3> FaceNX : register(u1);
RWTexture3D<float3> FacePY : register(u2);
RWTexture3D<float3> FaceNY : register(u3);
RWTexture3D<float3> FacePZ : register(u4);
RWTexture3D<float3> FaceNZ : register(u5);
RWTexture3D<uint4> Info : register(u6);  // xyz: reaches +X -X, +Y -Y, +Z -Z as halves; w: PackProbeState

[numthreads(4, 4, 4)] void main(uint3 dtid : SV_DispatchThreadID) {
	if (any(dtid >= kProbeDim))
		return;
	const ProbeRecord r = Probes[ClipmapLinear(dtid)];
	// A record from another world position (not yet updated after a scroll) counts as invalid.
	const int3 base = InteriorBase;
	const int3 wi = ClipmapWorldIndex(dtid, base);
	const float valid = r.tag == PackWorldIndex(wi) && !RecordMoved(r) ? saturate(r.valid) : 0.0;
	FacePX[dtid] = RecordFace(r, 0) * valid;
	FaceNX[dtid] = RecordFace(r, 1) * valid;
	FacePY[dtid] = RecordFace(r, 2) * valid;
	FaceNY[dtid] = RecordFace(r, 3) * valid;
	FacePZ[dtid] = RecordFace(r, 4) * valid;
	FaceNZ[dtid] = RecordFace(r, 5) * valid;
	Info[dtid] = uint4(r.c.yzw, PackProbeState(valid, RecordOffset(r)));
}
