#include "ScreenSpacePhysicalParticles/Actors/ActorGeneratedUV.hlsli"
CoatingReferenceVertex main(uint vertex : SV_VertexID)
{
	CoatingBindVertex source = ActorCoatingBindPositions[vertex - FirstCoatingVertex];
	CoatingReferenceVertex output;
	output.Position = float4(source.Position, 1);
	output.UV = float2(f16tof32(source.MaterialUV & 0xffff), f16tof32(source.MaterialUV >> 16));
	return output;
}
