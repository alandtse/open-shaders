#ifndef __SNOW_DEFORMATION_UPDATE_PARAMS_HLSLI__
#define __SNOW_DEFORMATION_UPDATE_PARAMS_HLSLI__

#define MAX_STAMPS 96
#include "SnowDeformation/Surface.hlsli"
#define TILE_TEXELS SD_TILE_TEXELS
#define FIELD_TEXELS SD_FIELD_TEXELS

cbuffer UpdateParams : register(b0)
{
	float4 Control;
	float4 Shape;
	float4 Options;
	float4 EyeOffset;
	float4 Probe;
	int4 OriginCell;
	int4 BlanketCell;
	float4 BlanketShape;
	float4 BlanketFade;
	float4 Coarse;
	float4 MaterialOrigin;
	float4 SurfaceResponse[8];  // depth, radius, rim, per-frame retention
	float4 Stamps[MAX_STAMPS];
	float4 StampShape[MAX_STAMPS];
	float4 StampMotion[MAX_STAMPS];
	float4 StampSurface[MAX_STAMPS];
	float4 StampBounds[MAX_STAMPS];
};

#endif
