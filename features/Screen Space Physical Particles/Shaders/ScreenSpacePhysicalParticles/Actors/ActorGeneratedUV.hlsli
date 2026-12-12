#ifndef SSPP_ACTOR_GENERATED_UV
#define SSPP_ACTOR_GENERATED_UV
struct CoatingReferenceVertex
{
	float4 Position: SV_POSITION;
	float2 UV: TEXCOORD0;
};
#ifdef VSHADER
#	if defined(SSPP_COATING_LIGHTING_BINDINGS)
#		include "ScreenSpacePhysicalParticles/Actors/ActorCoatingDrawData.hlsli"
#		define SSPP_COATING_BIND_POSITIONS_REGISTER t125
#	else
cbuffer CoatingCoordinates : register(b13)
{
	uint CoordinatesEnabled, FirstCoatingVertex;
	uint2 CoordinatePadding;
};
#		define SSPP_COATING_BIND_POSITIONS_REGISTER t123
#	endif
struct CoatingBindVertex
{
	float3 Position;
	uint MaterialUV;
};
StructuredBuffer<CoatingBindVertex> ActorCoatingBindPositions : register(SSPP_COATING_BIND_POSITIONS_REGISTER);
float3 CoatingBindPosition(uint vertex, float3 fallback)
{
	float3 position = fallback;
	[branch] if (CoordinatesEnabled == 2) position = ActorCoatingBindPositions[vertex - FirstCoatingVertex].Position;
	return position;
}
#else
struct CoatingTriangle
{
	float4 U, V;
};
StructuredBuffer<CoatingTriangle> ActorGeneratedUV : register(t123);
float2 GeneratedCoatingUV(uint primitive, float3 modelPosition)
{
	CoatingTriangle mapping = ActorGeneratedUV[primitive];
	return float2(dot(mapping.U, float4(modelPosition, 1)), dot(mapping.V, float4(modelPosition, 1)));
}
#endif
#endif
