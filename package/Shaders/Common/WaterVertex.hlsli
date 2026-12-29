#ifndef WATER_VERTEX_HLSLI
#define WATER_VERTEX_HLSLI

struct VS_OUTPUT
{
#if defined(SPECULAR) || defined(UNDERWATER)
	float4 HPosition: SV_POSITION0;
	float4 FogParam: COLOR0;
	float4 WPosition: TEXCOORD0;
	float4 TexCoord1: TEXCOORD1;
	float4 TexCoord2: TEXCOORD2;
#	if defined(WADING_RT) || defined(WADING) || (defined(FLOWMAP) && (defined(REFRACTIONS) || defined(BLEND_NORMALS))) || (defined(VERTEX_ALPHA_DEPTH) && defined(VC)) || ((defined(SPECULAR) && NUM_SPECULAR_LIGHTS == 0) && defined(FLOWMAP) /*!defined(NORMAL_TEXCOORD) && !defined(BLEND_NORMALS) && !defined(VC)*/)
	float4 TexCoord3: TEXCOORD3;
#	endif
#	if defined(FLOWMAP)
	nointerpolation float2 TexCoord4: TEXCOORD4;
#	endif
#	if NUM_SPECULAR_LIGHTS == 0
	float4 MPosition: TEXCOORD5;
#	endif
#endif

#if defined(SIMPLE)
	float4 HPosition: SV_POSITION0;
	float4 FogParam: COLOR0;
	float4 WPosition: TEXCOORD0;
	float4 TexCoord1: TEXCOORD1;
	float4 TexCoord2: TEXCOORD2;
	float4 MPosition: TEXCOORD5;
#endif

#if defined(LOD)
	float4 HPosition: SV_POSITION0;
	float4 FogParam: COLOR0;
	float4 WPosition: TEXCOORD0;
	float4 TexCoord1: TEXCOORD1;
#endif

#if defined(STENCIL)
	float4 HPosition: SV_POSITION0;
	float4 WorldPosition: POSITION1;
	float4 PreviousWorldPosition: POSITION2;
#endif

	float4 NormalsScale: TEXCOORD8;
#if !defined(VR) && !defined(STENCIL)
	float2 LiftGradient: TEXCOORD9;  // Zero on the native VS path. The domain shader adds the surface slope.
#endif
#if defined(VR) && !defined(HULLSHADER) && !defined(DOMAINSHADER)
	float ClipDistance: SV_ClipDistance0;  // o11
	float CullDistance: SV_CullDistance0;  // p11
#endif                                     // VR
};

#endif
