// Color stores world Z; solid capture uses MAX blending while water capture clips against LAND depth.
#include "ScreenSpacePhysicalParticles/HeightFieldCollision.hlsli"

cbuffer Capture : register(b0)
{
	float4 WorldRow0;
	float4 WorldRow1;
	float4 WorldRow2;
	float2 CaptureCenter;
	float CaptureHalfExtent;
	float CaptureTopZ;
	float CaptureBottomZ;
	float OcclusionTopZ;
	float OcclusionBottomZ;
	float CapturePadding;
};

struct VS_INPUT
{
	float4 Position: POSITION0;
};

struct VS_OUTPUT
{
	float4 Position: SV_POSITION;
	float WorldZ: TEXCOORD0;
};

struct WaterSurface
{
	float2 Minimum;
	float2 Maximum;
	float Height;
	float3 Padding;
};

float WorldHeightToDepth(float worldZ)
{
	return saturate((CaptureTopZ - worldZ) / max(CaptureTopZ - CaptureBottomZ, 1.0f));
}

#if (defined(VSHADER) && !defined(WATER_VSHADER)) || defined(WATER_TERRAIN_VSHADER)
VS_OUTPUT main(VS_INPUT input)
{
	float3 worldPosition = float3(
		dot(WorldRow0.xyz, input.Position.xyz) + WorldRow0.w,
		dot(WorldRow1.xyz, input.Position.xyz) + WorldRow1.w,
		dot(WorldRow2.xyz, input.Position.xyz) + WorldRow2.w);
	float2 ndc = (worldPosition.xy - CaptureCenter) / CaptureHalfExtent;

	VS_OUTPUT output;
#	if defined(WATER_TERRAIN_VSHADER)
	output.Position = float4(ndc, WorldHeightToDepth(worldPosition.z), 1.0f);
#	else
	output.Position = float4(ndc, 0.5f, 1.0f);
#	endif
	output.WorldZ = worldPosition.z;
	return output;
}
#endif

#if defined(WATER_VSHADER)
StructuredBuffer<WaterSurface> WaterSurfaces : register(t0);

VS_OUTPUT main(uint vertexID : SV_VertexID, uint instanceID : SV_InstanceID)
{
	static const float2 corners[6] = {
		float2(0.0f, 0.0f),
		float2(1.0f, 0.0f),
		float2(0.0f, 1.0f),
		float2(0.0f, 1.0f),
		float2(1.0f, 0.0f),
		float2(1.0f, 1.0f)
	};
	WaterSurface surface = WaterSurfaces[instanceID];
	float2 worldXY = lerp(surface.Minimum, surface.Maximum, corners[vertexID]);
	float2 ndc = (worldXY - CaptureCenter) / CaptureHalfExtent;

	VS_OUTPUT output;
	output.Position = float4(ndc, WorldHeightToDepth(surface.Height), 1.0f);
	output.WorldZ = surface.Height;
	return output;
}
#endif

#if defined(PSHADER) && !defined(WATER_PSHADER)
struct CaptureOutput
{
	float height: SV_Target0;
	float occlusion: SV_Target1;
	float terrain: SV_Target2;
};

CaptureOutput main(VS_OUTPUT input)
{
	CaptureOutput output;
	if (input.WorldZ > OcclusionTopZ || input.WorldZ < OcclusionBottomZ)
		discard;
	output.height = (input.WorldZ <= CaptureTopZ && input.WorldZ >= CaptureBottomZ) ? input.WorldZ : SSPP_ORTHOGRAPHIC_MISSING_HEIGHT;
	output.occlusion = input.WorldZ;
	output.terrain = output.height;
	return output;
}
#endif

#if defined(WATER_PSHADER)
float main(VS_OUTPUT input) : SV_Target0
{
	if (input.WorldZ > CaptureTopZ || input.WorldZ < CaptureBottomZ)
		discard;
	return input.WorldZ;
}
#endif
