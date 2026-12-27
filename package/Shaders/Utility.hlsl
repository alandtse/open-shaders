#include "Common/Color.hlsli"
#include "Common/FrameBuffer.hlsli"
#include "Common/LodLandscape.hlsli"
#include "Common/Math.hlsli"
#include "Common/Permutation.hlsli"
#include "Common/Random.hlsli"
#include "Common/ReverseZ.hlsli"
#include "Common/SharedData.hlsli"
#include "Common/Skinned.hlsli"
#if defined(VSHADER)
#	include "Common/TreeWind.hlsli"
#endif
#include "Common/VR.hlsli"
#if defined(PSHADER) && (defined(INTERIOR_WINDOW_PANE) || defined(INTERIOR_WINDOW_CASTER) || defined(RENDER_SHADOWMASK))
#	include "Common/WindowShadow.hlsli"
#endif

static const float CarriedShadowAngularBias = 0.012;
static const float CarriedShadowMaxRelativeBias = 0.04;

#if defined(RENDER_SHADOWMASK) || defined(RENDER_SHADOWMASKSPOT) || defined(RENDER_SHADOWMASKPB) || defined(RENDER_SHADOWMASKDPB)
#	define RENDER_SHADOWMASK_ANY
#endif

#if defined(VSHADER)
struct VS_INPUT
{
	float4 PositionMS: POSITION0;

#	if defined(TEXTURE)
	float2 TexCoord: TEXCOORD0;
#	endif

#	if defined(NORMALS)
	float4 Normal: NORMAL0;
	float4 Bitangent: BINORMAL0;
#	endif
#	if defined(VC)
	float4 Color: COLOR0;
#	endif
#	if defined(SKINNED)
	float4 BoneWeights: BLENDWEIGHT0;
	float4 BoneIndices: BLENDINDICES0;
#	endif
#	if defined(VR)
	uint InstanceID: SV_INSTANCEID;
#	endif  // VR
};
#endif

struct PS_INPUT
{
	float4 PositionCS: SV_POSITION0;

#if !(defined(RENDER_DEPTH) && defined(RENDER_SHADOWMASK_ANY)) && SHADOWFILTER != 2
#	if (defined(ALPHA_TEST) && ((!defined(RENDER_DEPTH) && !defined(RENDER_SHADOWMAP)) || defined(RENDER_SHADOWMAP_PB))) || defined(RENDER_NORMAL) || defined(DEBUG_SHADOWSPLIT) || defined(RENDER_BASE_TEXTURE)
	float4 TexCoord0: TEXCOORD0;
#	endif

#	if defined(RENDER_NORMAL)
	float4 Normal: TEXCOORD1;
#	endif

#	if defined(RENDER_SHADOWMAP_PB)
	float4 TexCoord1: TEXCOORD2;
#	elif defined(ALPHA_TEST) && (defined(RENDER_DEPTH) || defined(RENDER_SHADOWMAP))
	float4 TexCoord1: TEXCOORD2;
#	elif defined(ADDITIONAL_ALPHA_MASK)
	float2 TexCoord1: TEXCOORD2;
#	endif

#	if defined(LOCALMAP_FOGOFWAR)
	float Alpha: TEXCOORD3;
#	endif

#	if defined(RENDER_SHADOWMASK_ANY)
	float4 PositionMS: TEXCOORD5;
#	endif

#	if defined(ALPHA_TEST) && defined(VC) && defined(RENDER_SHADOWMASK_ANY)
	float2 Alpha: TEXCOORD4;
#	elif (defined(ALPHA_TEST) && defined(VC) && !defined(TREE_ANIM)) || defined(RENDER_SHADOWMASK_ANY)
	float Alpha: TEXCOORD4;
#	endif

#	if defined(DEBUG_SHADOWSPLIT)
	float Depth: TEXCOORD2;
#	endif
#endif
#if defined(VR)
	float ClipDistance: SV_ClipDistance0;  // o11
	float CullDistance: SV_CullDistance0;  // p11
	uint EyeIndex: EYEIDX0;
#elif defined(INTERIOR_WINDOW_PANE)
	float ClipDistance: SV_ClipDistance0;
#endif
#if (defined(RENDER_SHADOWMAP) || defined(INTERIOR_WINDOW_CASTER)) && !defined(RENDER_SHADOWMAP_PB) && !defined(INTERIOR_WINDOW_PANE)
	float2 CasterClipZW: TEXCOORD7;
#elif defined(INTERIOR_WINDOW_PANE)
	nointerpolation uint TransmitOnly: TEXCOORD7;
#endif
};

#if defined(RENDER_SHADOWMAP_PB)
struct VS_OUTPUT : PS_INPUT
{
	float3 ViewPos: TEXCOORD6;
};
#else
typedef PS_INPUT VS_OUTPUT;
#endif

#ifdef VSHADER
cbuffer PerTechnique : register(b0)
{
#	if !defined(VR)
	float4 HighDetailRange[1] : packoffset(c0);  // loaded cells center in xy, size in zw
	float2 ParabolaParam : packoffset(c1);       // inverse radius in x, y is 1 for forward hemisphere or -1 for backward hemisphere
#	else
	float4 HighDetailRange[2] : packoffset(c0);  // loaded cells center in xy, size in zw
	float2 ParabolaParam : packoffset(c2);       // inverse radius in x, y is 1 for forward hemisphere or -1 for backward hemisphere
#	endif  // VR
};

static const float CarriedCasterNearDistance = 12.0;

cbuffer PerMaterial : register(b1)
{
	float4 TexcoordOffset : packoffset(c0);
};

cbuffer PerGeometry : register(b2)
{
#	if !defined(VR)
	float4 ShadowFadeParam : packoffset(c0);
	row_major float4x4 World[1] : packoffset(c1);
	float4 EyePos[1] : packoffset(c5);
	float4 WaterParams : packoffset(c6);
	float4 TreeParams : packoffset(c7);
#	else
	float4 ShadowFadeParam : packoffset(c0);
	row_major float4x4 World[2] : packoffset(c1);
	float4 EyePos[2] : packoffset(c9);
	float4 WaterParams : packoffset(c11);
	float4 TreeParams : packoffset(c12);
#	endif  // VR
};

float2 SmoothSaturate(float2 value)
{
	return value * value * (3 - 2 * value);
}

#	if defined(TREE_WIND) && defined(VC) && !defined(TREE_ANIM) && !defined(LOD_LANDSCAPE) && !defined(SKINNED)
#		define TREE_WIND_VS
#		include "TreeWind/TreeWind.hlsli"
#	endif

#	if defined(EM_TERRAIN_VT) && defined(LOD_LANDSCAPE) && !defined(RENDER_SHADOWMAP)
#		define EM_LOD_TERRAIN_VS
#		include "ExtendedMaterials/ExtendedMaterialsLodTerrain.hlsli"
#	endif

#	if defined(TREE_WIND_VS)
VS_OUTPUT main(VS_INPUT input, uint vertexID : SV_VertexID)
#	else
VS_OUTPUT main(VS_INPUT input)
#	endif
{
	VS_OUTPUT vsout;

	uint eyeIndex = Stereo::GetEyeIndexVS(
#	if defined(VR)
		input.InstanceID
#	endif
	);
#	if defined(LOD_OBJECT)
	const bool treeBendEnabled = false;
#	else
	const bool treeBendEnabled = (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::TreeBend) != 0;
#	endif

#	if (defined(RENDER_DEPTH) && defined(RENDER_SHADOWMASK_ANY)) || SHADOWFILTER == 2
	vsout.PositionCS.xy = input.PositionMS.xy;
#		if defined(RENDER_SHADOWMASKDPB) || defined(RENDER_SHADOWMASKSPOT) || defined(RENDER_SHADOWMASKPB)
	vsout.PositionCS.z = FrameBuffer::ToNativeDepth(ShadowFadeParam.z);
#		else
	vsout.PositionCS.z = FrameBuffer::ToNativeDepth(HighDetailRange[eyeIndex].x);
#		endif
	vsout.PositionCS.w = 1;
#	elif defined(STENCIL_ABOVE_WATER)
	vsout.PositionCS.y = WaterParams.x * 2 + input.PositionMS.y;
	vsout.PositionCS.xzw = input.PositionMS.xzw;
#	else

	precise float4 positionMS = float4(input.PositionMS.xyz, 1.0);
	float4 positionCS = float4(0, 0, 0, 0);
#		if defined(SKINNED)
	precise int4 boneIndices = 765.01.xxxx * input.BoneIndices.xyzw;
	float3x4 worldMatrix = Skinned::GetBoneTransformMatrix(
		Bones, boneIndices, FrameBuffer::CameraPosAdjust[eyeIndex].xyz, input.BoneWeights);
#		else
	float3x4 worldMatrix = (float3x4)World[eyeIndex];
#		endif
	TreeWind::Sample treeWindSample;
	treeWindSample.trunkVelocity = 0.0.xxx;
	treeWindSample.leafAnimationStrength = 0.0;
	if (treeBendEnabled) {
		TreeWind::SamplePositions treeSamplePositions = TreeWind::BuildSamplePositions(
			worldMatrix, FrameBuffer::CameraPosAdjust[eyeIndex].xyz);
		float2 treeTransientInfluence = float2(
			Permutation::TreeTransientWindInfluence, Permutation::TreeLeafTransientWindInfluence);
#		if defined(VC) && defined(NORMALS) && defined(TREE_ANIM)
#			if defined(SKINNED)
		float3 leafWorldPosition =
			mul(positionMS, transpose(worldMatrix)).xyz + FrameBuffer::CameraPosAdjust[eyeIndex].xyz;
#			else
		float3 leafWorldPosition =
			mul(World[eyeIndex], positionMS).xyz + FrameBuffer::CameraPosAdjust[eyeIndex].xyz;
#			endif
		treeWindSample = TreeWind::SampleCurrent(
			treeSamplePositions, leafWorldPosition, treeTransientInfluence);
#		else
		treeWindSample = TreeWind::SampleCurrent(
			treeSamplePositions, treeTransientInfluence);
#		endif
	}

	float3 normalMS = float3(1, 1, 1);
#		if defined(NORMALS)
	normalMS = input.Normal.xyz * 2 - 1;
#		endif

#		if defined(VC) && defined(NORMALS) && defined(TREE_ANIM)
	float leafAnimationStrength = treeBendEnabled ?
	                                  treeWindSample.leafAnimationStrength :
	                                  TreeParams.z;
	float2 leafPhase = float2(0.1, 0.25) * (TreeParams.w * TreeParams.y * TreeParams.x) +
	                   dot(input.PositionMS.xyz, 1.0.xxx) + 0.5;
	float2 treeTmp1 = SmoothSaturate(abs(2 * frac(leafPhase) - 1));
	float normalMult = (treeTmp1.x + 0.1 * treeTmp1.y) * input.Color.w * leafAnimationStrength;
	positionMS.xyz += normalMS.xyz * normalMult;
#		endif

#		if defined(TREE_WIND_VS)
	// Same offset as Lighting.hlsl, so depth and shadow passes match the swaying trees
	if (TreeLodWind::IsEnabled()) {
		float nearScale = TreeLodWind::GetNearScale((float3x4)World[eyeIndex], input.PositionMS.xyz);
		positionMS.xy += TreeLodWind::GetOffset(input.PositionMS.xyz, TreeLodWind::Wind.x, vertexID, nearScale);
	}
#		endif

#		if defined(EM_LOD_TERRAIN_VS)
	// Mirrors Lighting.hlsl's LOD land snap, so the depth prepass matches the colour pass: a colour pass below the
	// prepass depth fails its depth test and leaves holes.
	positionMS.z += LodTerrainSnap(mul(World[eyeIndex], positionMS).xyz, eyeIndex) * rcp(World[eyeIndex][2][2]);
#		endif
#		if defined(LOD_LANDSCAPE)
	positionMS = LodLandscape::AdjustLodLandscapeVertexPositionMS(positionMS, World[eyeIndex], HighDetailRange[eyeIndex]);
#		endif

	float3x3 treeBendNormalTransform = (float3x3)Math::IdentityMatrix;
#		if defined(SKINNED)
	precise float4 positionWS = float4(mul(positionMS, transpose(worldMatrix)), 1);
	if (treeBendEnabled) {
		float3 restWorldPosition = mul(float4(input.PositionMS.xyz, 1.0), transpose(worldMatrix));
		positionWS.xyz += TreeWind::GetWorldDisplacement(
			restWorldPosition, positionWS.xyz, worldMatrix,
			treeWindSample.trunkVelocity.xy, treeBendNormalTransform);
	}

	positionCS = mul(FrameBuffer::CameraViewProj[eyeIndex], positionWS);
#		else
	if (treeBendEnabled) {
		precise float4 positionWS = mul(World[eyeIndex], positionMS);
		float3 restWorldPosition = mul(World[eyeIndex], float4(input.PositionMS.xyz, 1.0)).xyz;
		positionWS.xyz += TreeWind::GetWorldDisplacement(
			restWorldPosition, positionWS.xyz, worldMatrix,
			treeWindSample.trunkVelocity.xy, treeBendNormalTransform);
		positionCS = mul(FrameBuffer::CameraViewProj[eyeIndex], positionWS);
	} else {
		precise float4x4 modelViewProj = mul(FrameBuffer::CameraViewProj[eyeIndex], World[eyeIndex]);
		positionCS = mul(modelViewProj, positionMS);
	}
#		endif

#		if defined(RENDER_SHADOWMAP) && !defined(RENDER_SHADOWMAP_PB)
	vsout.CasterClipZW = positionCS.zw;
#		endif
#		if defined(RENDER_SHADOWMAP) && defined(RENDER_SHADOWMAP_CLAMPED)
	positionCS.z = max(0, positionCS.z);
#		endif

#		if defined(LOD_LANDSCAPE)
	vsout.PositionCS = LodLandscape::AdjustLodLandscapeVertexPositionCS(positionCS);
#		elif defined(RENDER_SHADOWMAP_PB)
	float3 positionCSPerspective = positionCS.xyz / positionCS.w;
	float3 shadowDirection = normalize(normalize(positionCSPerspective) + float3(0, 0, ParabolaParam.y));
	vsout.PositionCS.xy = shadowDirection.xy / shadowDirection.z;
	vsout.PositionCS.z = ParabolaParam.x * length(positionCSPerspective);
	vsout.PositionCS.w = positionCS.w;
	vsout.ViewPos = positionCSPerspective;
#		else
	vsout.PositionCS = positionCS;
#		endif

#		if defined(RENDER_NORMAL)
	float3 normalVS = float3(1, 1, 1);
#			if defined(SKINNED)
	float3x3 boneRSMatrix = Skinned::GetBoneRSMatrix(Bones, boneIndices, input.BoneWeights);
	normalMS = normalize(mul(normalMS, transpose(boneRSMatrix)));
	if (treeBendEnabled)
		normalMS = normalize(mul(treeBendNormalTransform, normalMS));
	normalVS = mul(FrameBuffer::CameraView[eyeIndex], float4(normalMS, 0)).xyz;
#			else
	normalVS = mul(mul(FrameBuffer::CameraView[eyeIndex], World[eyeIndex]), float4(normalMS, 0)).xyz;
	if (treeBendEnabled) {
		float3 normalWS = mul(World[eyeIndex], float4(normalMS, 0.0)).xyz;
		normalVS = mul(FrameBuffer::CameraView[eyeIndex],
			float4(normalize(mul(treeBendNormalTransform, normalWS)), 0.0))
		               .xyz;
	}
#			endif
#			if defined(RENDER_NORMAL_CLAMP)
	normalVS = max(min(normalVS, 0.1), -0.1);
#			endif
	vsout.Normal.xyz = normalVS;

#			if defined(VC)
	vsout.Normal.w = input.Color.w;
#			else
	vsout.Normal.w = 1;
#			endif

#		endif

#		if (defined(ALPHA_TEST) && ((!defined(RENDER_DEPTH) && !defined(RENDER_SHADOWMAP)) || defined(RENDER_SHADOWMAP_PB))) || defined(RENDER_NORMAL) || defined(DEBUG_SHADOWSPLIT) || defined(RENDER_BASE_TEXTURE)
	float4 texCoord = float4(0, 0, 1, 1);
	texCoord.xy = input.TexCoord * TexcoordOffset.zw + TexcoordOffset.xy;

#			if defined(RENDER_NORMAL)
	texCoord.z = max(1, 0.0013333333 * FrameBuffer::ToStandardClipZ(positionCS) + 0.8);

	float falloff = 1;
#				if defined(RENDER_NORMAL_FALLOFF)
#					if defined(SKINNED)
	falloff = dot(normalMS, normalize(EyePos[eyeIndex].xyz - positionWS.xyz));
#					else
	falloff = dot(normalMS, normalize(EyePos[eyeIndex].xyz - positionMS.xyz));
#					endif
#				endif
	texCoord.w = EyePos[eyeIndex].w * falloff;
#			endif

	vsout.TexCoord0 = texCoord;
#		endif

#		if defined(RENDER_SHADOWMAP_PB)
	vsout.TexCoord1.x = ParabolaParam.x * length(positionCSPerspective);
	vsout.TexCoord1.y = positionCS.w;
	precise float parabolaParam = ParabolaParam.y * positionCS.z;
	vsout.TexCoord1.z = parabolaParam * 0.5 + 0.5;
	vsout.TexCoord1.w = (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::CarriedShadowLight) != 0 ?
	                        min(ParabolaParam.x * CarriedCasterNearDistance, CarriedCasterNearDistance / 256.0) :
	                        0.0;
#		elif defined(ALPHA_TEST) && (defined(RENDER_DEPTH) || defined(RENDER_SHADOWMAP))
	float4 texCoord1 = float4(0, 0, 0, 0);
	texCoord1.xy = positionCS.zw;
	texCoord1.zw = input.TexCoord * TexcoordOffset.zw + TexcoordOffset.xy;

	vsout.TexCoord1 = texCoord1;
#		elif defined(ADDITIONAL_ALPHA_MASK)
	vsout.TexCoord1 = positionCS.zw;
#		elif defined(DEBUG_SHADOWSPLIT)
	vsout.Depth = positionCS.z;
#		endif

#		if defined(RENDER_SHADOWMASK_ANY)
	float3 fadePositionCS = FrameBuffer::ToStandardClip(positionCS);
	vsout.Alpha.x = 1 - pow(saturate(dot(fadePositionCS, fadePositionCS) / ShadowFadeParam.x), 8);

#			if defined(SKINNED)
	vsout.PositionMS.xyz = positionWS.xyz;
#			else
	vsout.PositionMS.xyz = positionMS.xyz;
#			endif
	vsout.PositionMS.w = FrameBuffer::ToStandardClipZ(positionCS);
#		endif

#		if (defined(ALPHA_TEST) && defined(VC)) || defined(LOCALMAP_FOGOFWAR)
#			if defined(RENDER_SHADOWMASK_ANY)
	vsout.Alpha.y = input.Color.w;
#			elif !defined(TREE_ANIM)
	vsout.Alpha.x = input.Color.w;
#			endif
#		endif

#	endif

#	if defined(OFFSET_DEPTH)
	vsout.PositionCS = FrameBuffer::OffsetClipDepth(vsout.PositionCS, 5.0);
#	endif

#	ifdef VR
	vsout.EyeIndex = eyeIndex;
	Stereo::VR_OUTPUT VRout = Stereo::GetVRVSOutput(vsout.PositionCS, eyeIndex);
	vsout.PositionCS = VRout.VRPosition;
	vsout.ClipDistance.x = VRout.ClipDistance;
	vsout.CullDistance.x = VRout.CullDistance;
#	endif  // VR
	return vsout;
}
#endif

struct PS_OUTPUT
{
	float4 Color: SV_Target0;
};

#ifdef PSHADER

SamplerState SampBaseSampler : register(s0);
SamplerState SampNormalSampler : register(s1);
SamplerState SampDepthSampler : register(s2);
SamplerState SampShadowMapSampler : register(s3);
SamplerComparisonState SampShadowMapSamplerComp : register(s4);
SamplerState SampStencilSampler : register(s5);
SamplerComparisonState SampFocusShadowMapSamplerComp : register(s6);
SamplerState SampGrayscaleSampler : register(s7);

Texture2D<float4> TexBaseSampler : register(t0);
Texture2D<float4> TexNormalSampler : register(t1);
Texture2D<float4> TexDepthUtilitySampler : register(t2);
Texture2DArray<float4> TexShadowMapSampler : register(t3);
Texture2DArray<float4> TexShadowMapSamplerComp : register(t4);
Texture2D<uint4> TexStencilSampler : register(t5);
Texture2DArray<float4> TexFocusShadowMapSamplerComp : register(t6);
Texture2D<float4> TexGrayscaleSampler : register(t7);

cbuffer PerTechnique : register(b0)
{
	float4 VPOSOffset : packoffset(c0);
	float4 ShadowSampleParam : packoffset(c1);    // fPoissonRadiusScale / iShadowMapResolution in z and w
	float4 EndSplitDistances : packoffset(c2);    // cascade end distances int xyz, cascade count int z
	float4 StartSplitDistances : packoffset(c3);  // cascade start ditances int xyz, 4 int z
	float4 FocusShadowFadeParam : packoffset(c4);
}

cbuffer PerMaterial : register(b1)
{
	float RefractionPower : packoffset(c0);
	float4 BaseColor : packoffset(c1);
}

cbuffer PerGeometry : register(b2)
{
	float4 DebugColor : packoffset(c0);
	float4 PropertyColor : packoffset(c1);
	float4 AlphaTestRef : packoffset(c2);
	float4 ShadowLightParam : packoffset(c3);  // Falloff in x, ShadowDistance squared in z
#	if !defined(VR)
	float4x3 FocusShadowMapProj[4] : packoffset(c4);
#		if defined(RENDER_SHADOWMASK)
	float4x3 ShadowMapProj[1][3] : packoffset(c16);  // 16, 19, 22
#		elif defined(RENDER_SHADOWMASKSPOT) || defined(RENDER_SHADOWMASKPB) || defined(RENDER_SHADOWMASKDPB)
	float4x4 ShadowMapProj[1][3] : packoffset(c16);
#		endif
#	else
	float4 VRUnknown : packoffset(c4);  // used to multiply by identity matrix, see e.g., 4202499.ps.bin.hlsl
										/*
										r1.x = dot(cb2[4].xz, icb[r0.w+0].xz);
										r1.x = r0.x * cb12[86].x + -r1.x;
										r0.w = (int)r0.w + 1;
										r0.w = (int)r0.w + -1;
										r0.w = dot(cb2[4].yw, icb[r0.w+0].xz);
										*/
	float4x3 FocusShadowMapProj[4] : packoffset(c5);
#		if defined(RENDER_SHADOWMASK)
	float4x3 ShadowMapProj[2][3] : packoffset(c29);  // VR has a couple of offsets of 3, e.g., {29, 32, 35} and {38, 41, 44}, compare to Flat which does [16, 19, 22]
#		elif defined(RENDER_SHADOWMASKSPOT) || defined(RENDER_SHADOWMASKPB) || defined(RENDER_SHADOWMASKDPB)
	float4x4 ShadowMapProj[2][3] : packoffset(c29);
#		endif
#	endif  // VR
}

#	if !defined(VR)
cbuffer AlphaTestRefCB : register(b11)
{
	float AlphaTestRefRS : packoffset(c0);
}
#	endif  // !VR

#	if SHADOWFILTER == 8
static const uint ShadowPCFSampleCount = 16;
#	else
static const uint ShadowPCFSampleCount = 8;
#	endif

float2 GetShadowPCFOffset(uint index)
{
#	if SHADOWFILTER == 8
	return Random::PoissonSampleOffsets16[index];
#	else
	return Random::SpiralSampleOffsets8[index];
#	endif
}

float SampleShadowPCF(Texture2DArray<float4> tex, SamplerComparisonState samp, float2 baseUV, float layerIndex, float compareValue, float2x2 rotationMatrix, float radius)
{
	float visibility = 0.0;
	[unroll] for (uint i = 0; i < ShadowPCFSampleCount; i++)
	{
		float2 offset = mul(GetShadowPCFOffset(i), rotationMatrix) * radius;
		visibility += tex.SampleCmpLevelZero(samp, float3(baseUV + offset, layerIndex), compareValue).x;
	}
	return visibility / ShadowPCFSampleCount;
}

float SampleShadow3x3(Texture2DArray<float4> tex, SamplerComparisonState samp, float2 baseUV, float layerIndex, float compareValue, float2 texelSize)
{
	float visibility = 0.0;
	[unroll] for (int y = -1; y <= 1; y++)
	{
		[unroll] for (int x = -1; x <= 1; x++)
		{
			const float2 uv = baseUV + float2(x, y) * texelSize;
			visibility += tex.SampleCmpLevelZero(samp, float3(uv, layerIndex), compareValue).x;
		}
	}
	return visibility / 9.0;
}

float SampleDualParaboloidShadowPCF(Texture2DArray<float4> tex, SamplerComparisonState samp, float2 baseUV, float layerIndex, float compareValue, float2x2 rotationMatrix, float radius, bool lowerHalf)
{
	float visibility = 0.0;
	[unroll] for (uint i = 0; i < ShadowPCFSampleCount; i++)
	{
		float2 offset = mul(GetShadowPCFOffset(i), rotationMatrix) * radius;
		float2 uv = baseUV + offset;
		uv.y = lowerHalf ? max(uv.y, 0.5) : min(uv.y, 0.5);
		visibility += tex.SampleCmpLevelZero(samp, float3(uv, layerIndex), compareValue).x;
	}
	return visibility / ShadowPCFSampleCount;
}

#	if defined(INTERIOR_WINDOW_CASTER) && !defined(RENDER_SHADOWMAP_PB)
void ClipWindowCaster(PS_INPUT input)
{
	// Clamping and raster bias flatten sunward meshes onto the cascade's near plane.
	WindowShadow::ClipSunwardCaster(input.PositionCS.xy, input.CasterClipZW.x / input.CasterClipZW.y);
}
#	endif

PS_OUTPUT main(PS_INPUT input)
{
	PS_OUTPUT psout;
#	if defined(INTERIOR_WINDOW_CASTER) && !defined(RENDER_SHADOWMAP_PB)
	ClipWindowCaster(input);
#	endif

#	if !defined(VR)
	uint eyeIndex = 0;
#	else
	uint eyeIndex = input.EyeIndex;
#	endif  // !VR
#	if defined(ADDITIONAL_ALPHA_MASK)
	uint2 alphaMask = input.PositionCS.xy;
	alphaMask.x = ((alphaMask.x << 2) & 12);
	alphaMask.x = (alphaMask.y & 3) | (alphaMask.x & ~3);
	const float maskValues[16] = {
		0.003922,
		0.533333,
		0.133333,
		0.666667,
		0.800000,
		0.266667,
		0.933333,
		0.400000,
		0.200000,
		0.733333,
		0.066667,
		0.600000,
		0.996078,
		0.466667,
		0.866667,
		0.333333,
	};

	if (AlphaTestRef.w - maskValues[alphaMask.x] < 0) {
		discard;
	}
#	endif

	float2 baseTexCoord = 0;
#	if !(defined(RENDER_DEPTH) && defined(RENDER_SHADOWMASK_ANY)) && SHADOWFILTER != 2
#		if (defined(RENDER_DEPTH) || defined(RENDER_SHADOWMAP)) && defined(ALPHA_TEST) && !defined(RENDER_SHADOWMAP_PB)
	baseTexCoord = input.TexCoord1.zw;
#		elif (defined(ALPHA_TEST) && ((!defined(RENDER_DEPTH) && !defined(RENDER_SHADOWMAP)) || defined(RENDER_SHADOWMAP_PB))) || defined(RENDER_NORMAL) || defined(DEBUG_SHADOWSPLIT) || defined(RENDER_BASE_TEXTURE)
	baseTexCoord = input.TexCoord0.xy;
#		endif
#	endif
#	if defined(RENDER_SHADOWMAP) && defined(ALPHA_TEST)
	float4 baseColor = TexBaseSampler.Sample(SampBaseSampler, baseTexCoord);
#	else
	float4 baseColor = TexBaseSampler.SampleBias(SampBaseSampler, baseTexCoord, SharedData::MipBias);
#	endif

#	if defined(RENDER_SHADOWMAP_PB)
	if (input.TexCoord1.z < 0 || input.TexCoord1.x < input.TexCoord1.w) {
		discard;
	}
#	endif

	float alpha = 1;
#	if defined(ALPHA_TEST) && !(defined(RENDER_SHADOWMASK_ANY) && defined(RENDER_DEPTH))
	alpha = baseColor.w;
#		if defined(DEPTH_WRITE_DECALS) && !defined(GRAYSCALE_MASK)
	alpha = saturate(1.05 * alpha);
#		endif
#		if defined(OPAQUE_EFFECT)
	alpha *= BaseColor.w * PropertyColor.w;
#		endif
#		if (defined(RENDER_DEPTH) || defined(RENDER_SHADOWMAP) || ((defined(RENDER_NORMAL) || defined(RENDER_NORMAL_CLEAR)) && defined(DEBUG_COLOR))) && defined(VC) && !defined(TREE_ANIM) && !defined(LOD_OBJECT)
	alpha *= input.Alpha;
#		elif defined(RENDER_SHADOWMASK_ANY) && defined(VC)
	alpha *= input.Alpha.y;
#		endif
#		if defined(GRAYSCALE_TO_ALPHA)
	float grayScaleColor = TexGrayscaleSampler.SampleBias(SampGrayscaleSampler, float2(baseColor.w, alpha), SharedData::MipBias).w;
	if (grayScaleColor - AlphaTestRef.x < 0) {
		discard;
	}
#		endif
#		if defined(GRAYSCALE_MASK)
	if (baseColor.y - AlphaTestRef.x < 0) {
		discard;
	}
#		elif !defined(RENDER_SHADOWMAP)
	if (alpha - AlphaTestRef.x < 0) {
		discard;
	}
#		endif
#	endif

#	if defined(RENDER_SHADOWMASK_ANY)
	float4 shadowColor = 1;

	uint stencilValue = 0;
	float shadowMapDepth = 0;
#		if defined(RENDER_DEPTH)
	float2 depthUv = input.PositionCS.xy * VPOSOffset.xy + VPOSOffset.zw;
	float depth = TexDepthUtilitySampler.Sample(SampDepthSampler, depthUv).x;

	shadowMapDepth = FrameBuffer::ToStandardDepth(depth);

#			if defined(FOCUS_SHADOW)
	uint3 stencilDimensions;
	TexStencilSampler.GetDimensions(0, stencilDimensions.x, stencilDimensions.y, stencilDimensions.z);
	stencilValue = TexStencilSampler.Load(float3(stencilDimensions.xy * depthUv, 0)).x;
#			endif
	depthUv = Stereo::ConvertFromStereoUV(depthUv * FrameBuffer::DynamicResolutionParams2.xy, eyeIndex);
	float4 positionCS = float4(2 * float2(depthUv.x, -depthUv.y + 1) - 1, depth, 1);
	float4 positionMS = mul(FrameBuffer::CameraViewProjInverse[eyeIndex], positionCS);
	positionMS.xyz = positionMS.xyz / positionMS.w;

	float fadeFactor = 1 - pow(saturate(dot(positionMS.xyz, positionMS.xyz) / ShadowLightParam.z), 8);
#		else
	float4 positionMS = input.PositionMS.xyzw;

	shadowMapDepth = positionMS.w;

	float fadeFactor = input.Alpha.x;
#		endif

	float noise = Random::InterleavedGradientNoise(Stereo::EyeStableNoiseCoord(input.PositionCS.xy, SharedData::BufferDim.xy), SharedData::FrameCount);

	float2 rotation;
	sincos(Math::TAU * noise, rotation.y, rotation.x);
	float2x2 rotationMatrix = float2x2(rotation.x, rotation.y, -rotation.y, rotation.x);

#		if defined(RENDER_SHADOWMASK)
	if (SharedData::InInterior)
		shadowColor = float4(0, 0, 0, 0);

	if (EndSplitDistances.z >= shadowMapDepth) {
		float4x3 lightProjectionMatrix = ShadowMapProj[eyeIndex][0];
		float shadowMapThreshold = AlphaTestRef.y;
		float cascadeIndex = 0;
		if (2.5 < EndSplitDistances.w && EndSplitDistances.y < shadowMapDepth) {
			lightProjectionMatrix = ShadowMapProj[eyeIndex][2];
			shadowMapThreshold = AlphaTestRef.z;
			cascadeIndex = 2;
		} else if (EndSplitDistances.x < shadowMapDepth) {
			lightProjectionMatrix = ShadowMapProj[eyeIndex][1];
			shadowMapThreshold = AlphaTestRef.z;
			cascadeIndex = 1;
		}

		float shadowVisibility = 0;

		float3 positionLS = mul(transpose(lightProjectionMatrix), float4(positionMS.xyz, 1)).xyz;
		float shadowMapCompareValue = positionLS.z - shadowMapThreshold;

#			if SHADOWFILTER == 0
		float shadowMapValue = TexShadowMapSampler.Sample(SampShadowMapSampler, float3(positionLS.xy, cascadeIndex)).x;
		if (shadowMapValue >= shadowMapCompareValue) {
			shadowVisibility = 1;
		}
#			elif SHADOWFILTER == 1
		shadowVisibility = TexShadowMapSamplerComp.SampleCmpLevelZero(SampShadowMapSamplerComp, float3(positionLS.xy, cascadeIndex), shadowMapCompareValue).x;
#			elif SHADOWFILTER == 2
		shadowVisibility = SampleShadow3x3(TexShadowMapSamplerComp, SampShadowMapSamplerComp, positionLS.xy, cascadeIndex, shadowMapCompareValue, ShadowSampleParam.zw);
#			elif SHADOWFILTER == 4 || SHADOWFILTER == 8
		shadowVisibility = SampleShadowPCF(TexShadowMapSamplerComp, SampShadowMapSamplerComp, positionLS.xy, cascadeIndex, shadowMapCompareValue, rotationMatrix, ShadowSampleParam.z);
#			endif

		if (SharedData::InInterior)
			shadowVisibility *= WindowShadow::Visibility(uint(cascadeIndex), positionLS);
		if (cascadeIndex < 1 && StartSplitDistances.y < shadowMapDepth) {
			float cascade1ShadowVisibility = 0;

			float3 cascade1PositionLS = mul(transpose(ShadowMapProj[eyeIndex][1]), float4(positionMS.xyz, 1)).xyz;
			float cascade1ShadowMapCompareValue = cascade1PositionLS.z - AlphaTestRef.z;

#			if SHADOWFILTER == 0
			float cascade1ShadowMapValue = TexShadowMapSampler.Sample(SampShadowMapSampler, float3(cascade1PositionLS.xy, 1)).x;
			if (cascade1ShadowMapValue >= cascade1ShadowMapCompareValue) {
				cascade1ShadowVisibility = 1;
			}
#			elif SHADOWFILTER == 1
			cascade1ShadowVisibility = TexShadowMapSamplerComp.SampleCmpLevelZero(SampShadowMapSamplerComp, float3(cascade1PositionLS.xy, 1), cascade1ShadowMapCompareValue).x;
#			elif SHADOWFILTER == 2
			cascade1ShadowVisibility = SampleShadow3x3(TexShadowMapSamplerComp, SampShadowMapSamplerComp, cascade1PositionLS.xy, 1, cascade1ShadowMapCompareValue, ShadowSampleParam.zw);
#			elif SHADOWFILTER == 4 || SHADOWFILTER == 8
			cascade1ShadowVisibility = SampleShadowPCF(TexShadowMapSamplerComp, SampShadowMapSamplerComp, cascade1PositionLS.xy, 1, cascade1ShadowMapCompareValue, rotationMatrix, ShadowSampleParam.z);
#			endif

			if (SharedData::InInterior)
				cascade1ShadowVisibility *= WindowShadow::Visibility(1, cascade1PositionLS);
			float cascade1BlendFactor = smoothstep(0, 1, (shadowMapDepth - StartSplitDistances.y) / (EndSplitDistances.x - StartSplitDistances.y));
			shadowVisibility = lerp(shadowVisibility, cascade1ShadowVisibility, cascade1BlendFactor);

			shadowMapThreshold = AlphaTestRef.z;
		}

		if (stencilValue != 0) {
			uint focusShadowIndex = stencilValue - 1;
			float3 focusShadowMapPosition = mul(transpose(FocusShadowMapProj[focusShadowIndex]), float4(positionMS.xyz, 1));
			float3 focusShadowMapUv = float3(focusShadowMapPosition.xy, StartSplitDistances.w + focusShadowIndex);
			float focusShadowMapCompareValue = focusShadowMapPosition.z - 3 * shadowMapThreshold;
#			if SHADOWFILTER == 4 || SHADOWFILTER == 8
			float focusShadowVisibility = SampleShadowPCF(TexFocusShadowMapSamplerComp, SampFocusShadowMapSamplerComp, focusShadowMapUv.xy, focusShadowMapUv.z, focusShadowMapCompareValue, rotationMatrix, ShadowSampleParam.z);
#			elif SHADOWFILTER == 2
			float focusShadowVisibility = SampleShadow3x3(TexFocusShadowMapSamplerComp, SampFocusShadowMapSamplerComp, focusShadowMapUv.xy, focusShadowMapUv.z, focusShadowMapCompareValue, ShadowSampleParam.zw);
#			else
			float focusShadowVisibility = TexFocusShadowMapSamplerComp.SampleCmpLevelZero(SampFocusShadowMapSamplerComp, focusShadowMapUv, focusShadowMapCompareValue).x;
#			endif
			float focusShadowFade = FocusShadowFadeParam[focusShadowIndex];
			shadowVisibility = min(shadowVisibility, lerp(1, focusShadowVisibility, focusShadowFade));
		}

		shadowColor.xyzw = lerp(1.0 * !SharedData::InInterior, shadowVisibility, fadeFactor);
	}
#		elif defined(RENDER_SHADOWMASKSPOT)
	float4 positionLS = mul(transpose(ShadowMapProj[eyeIndex][0]), float4(positionMS.xyz, 1));
	positionLS.xyz /= positionLS.w;
	float2 shadowMapUv = positionLS.xy * 0.5 + 0.5;
	float shadowBaseVisibility = 0;
#			if SHADOWFILTER == 0
	float shadowMapValue = TexShadowMapSampler.Sample(SampShadowMapSampler, float3(shadowMapUv, EndSplitDistances.x)).x;
	if (shadowMapValue >= positionLS.z - AlphaTestRef.y) {
		shadowBaseVisibility = 1;
	}
#			elif SHADOWFILTER == 1
	shadowBaseVisibility = TexShadowMapSamplerComp.SampleCmpLevelZero(SampShadowMapSamplerComp, float3(shadowMapUv, EndSplitDistances.x), positionLS.z - AlphaTestRef.y).x;
#			elif SHADOWFILTER == 2
	shadowBaseVisibility = SampleShadow3x3(TexShadowMapSamplerComp, SampShadowMapSamplerComp, shadowMapUv, EndSplitDistances.x, positionLS.z - AlphaTestRef.y, ShadowSampleParam.zw);
#			elif SHADOWFILTER == 4 || SHADOWFILTER == 8
	shadowBaseVisibility = SampleShadowPCF(TexShadowMapSamplerComp, SampShadowMapSamplerComp, shadowMapUv, EndSplitDistances.x, positionLS.z - AlphaTestRef.y, rotationMatrix, ShadowSampleParam.z);
#			endif
	float shadowVisibilityFactor = pow(2 * length(0.5 * positionLS.xy), ShadowLightParam.x);
	float shadowVisibility = shadowBaseVisibility - shadowVisibilityFactor * shadowBaseVisibility;

	if (stencilValue != 0) {
		uint focusShadowIndex = stencilValue - 1;
		float3 focusShadowMapPosition = mul(transpose(FocusShadowMapProj[focusShadowIndex]), float4(positionMS.xyz, 1));
		float3 focusShadowMapUv = float3(focusShadowMapPosition.xy, StartSplitDistances.w + focusShadowIndex);
		float focusShadowMapCompareValue = focusShadowMapPosition.z - 3 * AlphaTestRef.y;
		float focusShadowVisibility = 0;
#			if SHADOWFILTER == 0
		float shadowMapValue = TexShadowMapSampler.Sample(SampShadowMapSampler, focusShadowMapUv).x;
		if (shadowMapValue >= focusShadowMapCompareValue) {
			focusShadowVisibility = 1;
		}
#			elif SHADOWFILTER == 1
		focusShadowVisibility = TexShadowMapSamplerComp.SampleCmpLevelZero(SampShadowMapSamplerComp, focusShadowMapUv, focusShadowMapCompareValue).x;
#			elif SHADOWFILTER == 2
		focusShadowVisibility = SampleShadow3x3(TexShadowMapSamplerComp, SampShadowMapSamplerComp, focusShadowMapUv.xy, focusShadowMapUv.z, focusShadowMapCompareValue, ShadowSampleParam.zw);
#			elif SHADOWFILTER == 4 || SHADOWFILTER == 8
		focusShadowVisibility = SampleShadowPCF(TexShadowMapSamplerComp, SampShadowMapSamplerComp, focusShadowMapUv.xy, focusShadowMapUv.z, focusShadowMapCompareValue, rotationMatrix, ShadowSampleParam.z);
#			endif
		shadowVisibility = min(shadowVisibility, lerp(1, focusShadowVisibility, FocusShadowFadeParam[focusShadowIndex]));
	}

	shadowColor.xyzw = fadeFactor * shadowVisibility;
#		elif defined(RENDER_SHADOWMASKPB)
	float4 unadjustedPositionLS = mul(transpose(ShadowMapProj[eyeIndex][0]), float4(positionMS.xyz, 1));

	float shadowVisibility = 0;

	if (unadjustedPositionLS.z * 0.5 + 0.5 >= 0) {
		float3 positionLS = unadjustedPositionLS.xyz / unadjustedPositionLS.w;
		float3 lightDirection = normalize(normalize(positionLS) + float3(0, 0, 1));
		float2 shadowMapUv = lightDirection.xy / lightDirection.z * 0.5 + 0.5;
		float shadowMapCompareValue = saturate(length(positionLS) / ShadowLightParam.x) - AlphaTestRef.y;
#			if SHADOWFILTER == 0
		float shadowMapValue = TexShadowMapSampler.Sample(SampShadowMapSampler, float3(shadowMapUv, EndSplitDistances.x)).x;
		if (shadowMapValue >= shadowMapCompareValue) {
			shadowVisibility = 1;
		}
#			elif SHADOWFILTER == 1
		shadowVisibility = TexShadowMapSamplerComp.SampleCmpLevelZero(SampShadowMapSamplerComp, float3(shadowMapUv, EndSplitDistances.x), shadowMapCompareValue).x;
#			elif SHADOWFILTER == 2
		shadowVisibility = SampleShadow3x3(TexShadowMapSamplerComp, SampShadowMapSamplerComp, shadowMapUv, EndSplitDistances.x, shadowMapCompareValue, ShadowSampleParam.zw);
#			elif SHADOWFILTER == 4 || SHADOWFILTER == 8
		shadowVisibility = SampleDualParaboloidShadowPCF(TexShadowMapSamplerComp, SampShadowMapSamplerComp, shadowMapUv, EndSplitDistances.x, shadowMapCompareValue, rotationMatrix, ShadowSampleParam.z, false);
#			endif
	} else {
		shadowVisibility = 1;
	}

	shadowColor.xyzw = fadeFactor * shadowVisibility;
#		elif defined(RENDER_SHADOWMASKDPB)
	float3 positionLS = mul(transpose(ShadowMapProj[eyeIndex][0]), float4(positionMS.xyz, 1)).xyz;

	bool lowerHalf = positionLS.z * 0.5 + 0.5 < 0;
	float3 normalizedPositionLS = normalize(positionLS);

	float shadowMapCompareValue = saturate(length(positionLS) / ShadowLightParam.x) - AlphaTestRef.y;

	float3 positionOffset = lowerHalf ? float3(0, 0, -1) : float3(0, 0, 1);
	float3 lightDirection = normalize(normalizedPositionLS + positionOffset);
	float2 shadowMapUv = lightDirection.xy / lightDirection.z * 0.5 + 0.5;
	shadowMapUv.y = lowerHalf ? 1.0 - 0.5 * shadowMapUv.y : 0.5 * shadowMapUv.y;

	float shadowVisibility = 0;
#			if SHADOWFILTER == 0
	float shadowMapValue = TexShadowMapSampler.Sample(SampShadowMapSampler, float3(shadowMapUv, EndSplitDistances.x)).x;
	if (shadowMapValue >= shadowMapCompareValue) {
		shadowVisibility = 1;
	}
#			elif SHADOWFILTER == 1
	shadowVisibility = TexShadowMapSamplerComp.SampleCmpLevelZero(SampShadowMapSamplerComp, float3(shadowMapUv, EndSplitDistances.x), shadowMapCompareValue).x;
#			elif SHADOWFILTER == 2
	shadowVisibility = SampleShadow3x3(TexShadowMapSamplerComp, SampShadowMapSamplerComp, shadowMapUv, EndSplitDistances.x, shadowMapCompareValue, ShadowSampleParam.zw);
#			elif SHADOWFILTER == 4 || SHADOWFILTER == 8
	shadowVisibility = SampleDualParaboloidShadowPCF(TexShadowMapSamplerComp, SampShadowMapSamplerComp, shadowMapUv, EndSplitDistances.x, shadowMapCompareValue, rotationMatrix, ShadowSampleParam.z, lowerHalf);
#			endif

	shadowColor.xyzw = fadeFactor * shadowVisibility;
#		endif
#	endif

#	if defined(TEXTURE)
	float testAlpha = 1;
#		if defined(RENDER_SHADOWMASK_ANY)
	testAlpha = shadowColor.w;
#		elif defined(DEBUG_SHADOWSPLIT) || defined(RENDER_BASE_TEXTURE)
	testAlpha = baseColor.w;
#		elif defined(LOCALMAP_FOGOFWAR)
	testAlpha = input.Alpha;
#		elif (defined(RENDER_DEPTH) || defined(RENDER_SHADOWMAP)) && defined(ALPHA_TEST)
	testAlpha = alpha;
#		elif defined(STENCIL_ABOVE_WATER)
	testAlpha = 0.5;
#		elif defined(RENDER_NORMAL_CLEAR) && !defined(DEBUG_COLOR)
	testAlpha = 0;
#		endif
#		if !defined(INTERIOR_WINDOW_PANE)
	if (-AlphaTestRefRS + testAlpha < 0) {
		discard;
	}
#		endif
#	endif

#	if defined(INTERIOR_WINDOW_PANE)
	psout.Color = WindowShadow::EncodePane(input.TexCoord1.x / input.TexCoord1.y, testAlpha, AlphaTestRefRS, input.TransmitOnly != 0).xxxx;
#	elif defined(RENDER_SHADOWMASK_ANY)
	psout.Color.xyzw = shadowColor;
#	elif defined(DEBUG_SHADOWSPLIT)

	float3 splitFactor = 0;

	if (input.Depth < EndSplitDistances.x) {
		splitFactor.y += 1;
	}
	if (input.Depth < EndSplitDistances.w && input.Depth > EndSplitDistances.z) {
		splitFactor.y += 1;
		splitFactor.z += 1;
	}
	if (input.Depth < EndSplitDistances.y && input.Depth > EndSplitDistances.x) {
		splitFactor.z += 1;
	}
	if (input.Depth < EndSplitDistances.z && input.Depth > EndSplitDistances.y) {
		splitFactor.x += 1;
		splitFactor.y += 1;
	}

#		if defined(DEBUG_COLOR)
	psout.Color.xyz = (-splitFactor.xyz + DebugColor.xyz) * 0.9 + splitFactor.xyz;
#		else
	psout.Color.xyz = (-splitFactor.xyz + baseColor.xyz) * 0.9 + splitFactor.xyz;
#		endif

	psout.Color.w = baseColor.w;
#	elif defined(DEBUG_COLOR)
	psout.Color = float4(DebugColor.xyz, 1);
#	elif defined(RENDER_BASE_TEXTURE)
	psout.Color.xyzw = baseColor;
#		if defined(TRUE_PBR)
	psout.Color.xyz = Color::LinearToSrgb(baseColor.xyz);
#		endif
#	elif defined(LOCALMAP_FOGOFWAR)
	psout.Color = float4(0, 0, 0, input.Alpha);
#	elif defined(GRAYSCALE_MASK)
	psout.Color = float4(input.TexCoord1.x / input.TexCoord1.y, baseColor.yz, alpha);
#	elif (defined(RENDER_SHADOWMAP) && defined(ALPHA_TEST)) || defined(RENDER_SHADOWMAP_PB)
	psout.Color = float4(input.TexCoord1.xxx / input.TexCoord1.yyy, alpha);
#	elif defined(RENDER_DEPTH) && (defined(ALPHA_TEST) || defined(ADDITIONAL_ALPHA_MASK))
	psout.Color = float4(input.TexCoord1.x / input.TexCoord1.y, 1, 1, alpha);
#	elif defined(STENCIL_ABOVE_WATER)
	psout.Color = float4(1, 0, 0, 0.5);
#	elif defined(RENDER_NORMAL_CLEAR)
	psout.Color = float4(0.5, 0.5, 0, 0);
#	elif defined(RENDER_NORMAL)
	float2 normal = 2 * (-0.5 + TexNormalSampler.Sample(SampNormalSampler, input.TexCoord0.xy).xy);
#		if defined(RENDER_NORMAL_CLAMP)
	normal = clamp(normal, -0.1, 0.1);
#		endif
	psout.Color.xy = ((normal * 0.9 + input.Normal.xy) / input.TexCoord0.z) * 0.5 + 0.5;
	psout.Color.z = input.Normal.w * (RefractionPower * input.TexCoord0.w);
	psout.Color.w = 1;
#	else
	psout.Color = float4(1, 1, 1, 1);
#	endif

	return psout;
}

#endif

#if defined(GEOMETRYSHADER) && defined(RENDER_SHADOWMAP_PB)
static const float ParaboloidCos12Degrees = 0.9781476;
static const float ParaboloidCos20Degrees = 0.9396926;

/// A point of a triangle at barycentric weights w, projected onto this half the way the vertex shader projects a vertex.
VS_OUTPUT ParaboloidPoint(VS_OUTPUT a, VS_OUTPUT b, VS_OUTPUT c, float3 w, float hemisphere, float invRadius, bool onRim = false)
{
	VS_OUTPUT o = a;
#	if (defined(ALPHA_TEST) && ((!defined(RENDER_DEPTH) && !defined(RENDER_SHADOWMAP)) || defined(RENDER_SHADOWMAP_PB))) || defined(RENDER_NORMAL) || defined(DEBUG_SHADOWSPLIT) || defined(RENDER_BASE_TEXTURE)
	o.TexCoord0 = a.TexCoord0 * w.x + b.TexCoord0 * w.y + c.TexCoord0 * w.z;
#	endif
#	if defined(RENDER_NORMAL)
	o.Normal = a.Normal * w.x + b.Normal * w.y + c.Normal * w.z;
#	endif
#	if defined(LOCALMAP_FOGOFWAR)
	o.Alpha = a.Alpha * w.x + b.Alpha * w.y + c.Alpha * w.z;
#	elif (defined(ALPHA_TEST) && defined(VC) && !defined(TREE_ANIM))
	o.Alpha = a.Alpha * w.x + b.Alpha * w.y + c.Alpha * w.z;
#	endif
#	if defined(VR)
	o.ClipDistance = a.ClipDistance * w.x + b.ClipDistance * w.y + c.ClipDistance * w.z;
	o.CullDistance = a.CullDistance * w.x + b.CullDistance * w.y + c.CullDistance * w.z;
#	endif
	o.ViewPos = a.ViewPos * w.x + b.ViewPos * w.y + c.ViewPos * w.z;
	if (onRim)
		o.ViewPos.z = 0;
	o.TexCoord1 = a.TexCoord1 * w.x + b.TexCoord1 * w.y + c.TexCoord1 * w.z;
	const float distance = length(o.ViewPos);
	o.PositionCS.xy = o.ViewPos.xy / (o.ViewPos.z + hemisphere * distance);
	o.PositionCS.z = invRadius * distance;
	o.PositionCS.w = a.PositionCS.w * w.x + b.PositionCS.w * w.y + c.PositionCS.w * w.z;
	o.TexCoord1.x = o.PositionCS.z;
	o.TexCoord1.y = o.PositionCS.w;
	return o;
}

uint ParaboloidEdgeSplits(float cosine, bool onRim)
{
	if (cosine > ParaboloidCos12Degrees && !onRim)
		return 1;
	return cosine > ParaboloidCos20Degrees ? 2 : 4;
}

float2 ParaboloidRimTangent(float2 start, float2 end)
{
	// The tangents at the two endpoints enclose the arc that an ordinary chord cuts off.
	return (start + end) / (1 + dot(start, end));
}

void EmitParaboloidTriangle(VS_OUTPUT a, VS_OUTPUT b, VS_OUTPUT c, float hemisphere, float invRadius, inout TriangleStream<PS_INPUT> stream)
{
	const float3 da = normalize(a.ViewPos), db = normalize(b.ViewPos), dc = normalize(c.ViewPos);
	const float ab = dot(da, db), ac = dot(da, dc), bc = dot(db, dc);
	const bool3 onRim = float3(a.ViewPos.z, b.ViewPos.z, c.ViewPos.z) == 0;
	if (all(onRim) || min(a.TexCoord1.x, min(b.TexCoord1.x, c.TexCoord1.x)) == 0)
		return;
	const bool3 rimEdges = onRim.xxy && onRim.yzz;
	const bool rim = any(rimEdges);
	uint3 splits = uint3(ParaboloidEdgeSplits(ab, rimEdges.x), ParaboloidEdgeSplits(ac, rimEdges.y), ParaboloidEdgeSplits(bc, rimEdges.z));
	if (all(splits == 1)) {
		stream.Append((PS_INPUT)a);
		stream.Append((PS_INPUT)b);
		stream.Append((PS_INPUT)c);
		stream.RestartStrip();
		return;
	}

	// Keep the winding and place the rim at the base, or the shortest angular edge for an interior triangle.
	if (rim ? rimEdges.x : (ab >= bc && ab >= ac)) {
		const VS_OUTPUT oldC = c;
		c = b;
		b = a;
		a = oldC;
		splits = splits.yzx;
	} else if (rim ? rimEdges.y : ac >= bc) {
		const VS_OUTPUT oldA = a;
		a = b;
		b = c;
		c = oldA;
		splits = splits.zxy;
	}
	const uint rows = max(splits.x, splits.y);
	PS_INPUT left = (PS_INPUT)a, right = left;
	stream.Append(left);
	[loop] for (uint row = 1; row < rows; ++row)
	{
		const float t = float(row) / rows;
		const float v = round(t * splits.x) / splits.x;
		const float w = round(t * splits.y) / splits.y;
		left = (PS_INPUT)ParaboloidPoint(a, b, c, float3(1 - v, v, 0), hemisphere, invRadius);
		right = (PS_INPUT)ParaboloidPoint(a, b, c, float3(1 - w, 0, w), hemisphere, invRadius);
		stream.Append(left);
		stream.Append(right);
	}
	if (splits.z == 1) {
		stream.Append((PS_INPUT)b);
		stream.Append((PS_INPUT)c);
		stream.RestartStrip();
		return;
	}

	stream.RestartStrip();
	const float tMid = rim ? b.TexCoord1.x / (b.TexCoord1.x + c.TexCoord1.x) : 0.5;
	PS_INPUT mid = (PS_INPUT)ParaboloidPoint(a, b, c, float3(0, 1 - tMid, tMid), hemisphere, invRadius);
	if (splits.z == 2) {
		if (rim)
			mid.PositionCS.xy = ParaboloidRimTangent(b.PositionCS.xy, c.PositionCS.xy);
		stream.Append((PS_INPUT)c);
		stream.Append(right);
		stream.Append(mid);
		stream.Append(left);
		stream.Append((PS_INPUT)b);
	} else {
		float2 weights = float2(0.25, 0.75);
		if (rim) {
			const float2 chord = c.PositionCS.xy - b.PositionCS.xy;
			const float2 bisector = normalize(float2(chord.y, -chord.x));
			const float side = dot(bisector, b.PositionCS.xy);
			mid.PositionCS.xy = (side == 0 ? dot(bisector, a.PositionCS.xy) : side) < 0 ? -bisector : bisector;
			weights.x = tMid * b.TexCoord1.x / (b.TexCoord1.x + mid.TexCoord1.x);
			weights.y = lerp(tMid, 1, mid.TexCoord1.x / (mid.TexCoord1.x + c.TexCoord1.x));
		}
		PS_INPUT first = (PS_INPUT)ParaboloidPoint(a, b, c, float3(0, 1 - weights.x, weights.x), hemisphere, invRadius);
		PS_INPUT last = (PS_INPUT)ParaboloidPoint(a, b, c, float3(0, 1 - weights.y, weights.y), hemisphere, invRadius);
		if (rim) {
			first.PositionCS.xy = ParaboloidRimTangent(b.PositionCS.xy, mid.PositionCS.xy);
			last.PositionCS.xy = ParaboloidRimTangent(mid.PositionCS.xy, c.PositionCS.xy);
		}
		stream.Append((PS_INPUT)b);
		stream.Append(first);
		stream.Append(left);
		stream.Append(mid);
		stream.Append(right);
		stream.Append(last);
		stream.Append((PS_INPUT)c);
	}
	stream.RestartStrip();
}

// A triangle crossing the hemisphere plane is cut at it, so both halves end on the rim at the same point and the two halves of a shadow meet.
[maxvertexcount(28)] void main(triangle VS_OUTPUT input[3], inout TriangleStream<PS_INPUT> stream) {
	// TexCoord1.z holds hemisphere * z * 0.5 + 0.5, so (TexCoord1.z - 0.5) * z has the hemisphere's sign.
	float side[3];
	float signSum = 0;
	[unroll] for (uint i = 0; i < 3; i++)
	{
		side[i] = (input[i].TexCoord1.z - 0.5) * 2;
		signSum += side[i] * input[i].ViewPos.z;
	}
	const float hemisphere = signSum >= 0 ? 1.0 : -1.0;
	// TexCoord1.x is the depth, invRadius times the view length: read it off the corner farthest from the light.
	float invRadius = 0;
	float viewLength = 0;
	[unroll] for (uint j = 0; j < 3; j++)
	{
		const float cornerLength = length(input[j].ViewPos);
		if (cornerLength > viewLength) {
			viewLength = cornerLength;
			invRadius = input[j].TexCoord1.x / cornerLength;
		}
	}

	if (side[0] < 0 && side[1] < 0 && side[2] < 0)
		return;

	// A shallow caster spans different radial depths across the carried light's shadow filter.
	[branch] if (input[0].TexCoord1.w > 0)
	{
		const float3 normal = cross(input[1].ViewPos - input[0].ViewPos, input[2].ViewPos - input[0].ViewPos);
		const float normalDistance = abs(dot(normal, input[0].ViewPos));
		const float maxDistance = viewLength * length(normal);
		const float tangentDistance = sqrt(max(0, maxDistance * maxDistance - normalDistance * normalDistance));
		const float depthScale = 1 + min(CarriedShadowMaxRelativeBias, CarriedShadowAngularBias * tangentDistance / max(normalDistance, EPSILON_DIVISION));
		invRadius *= depthScale;
		[unroll] for (uint k = 0; k < 3; ++k)
		{
			input[k].PositionCS.z *= depthScale;
			input[k].TexCoord1.xw *= depthScale;
		}
	}

	if (side[0] >= 0 && side[1] >= 0 && side[2] >= 0) {
		EmitParaboloidTriangle(input[0], input[1], input[2], hemisphere, invRadius, stream);
		return;
	}

	// One or two corners lie behind the plane: the corners are turned so the lone one (in front or behind) comes first; the part in
	// front is then a triangle or a quad whose new corners sit on the plane, where both halves meet on the rim.
	const bool inFront0 = side[0] >= 0, inFront1 = side[1] >= 0, inFront2 = side[2] >= 0;
	const bool lone0 = inFront0 != inFront1 && inFront0 != inFront2;
	const bool lone1 = !lone0 && inFront1 != inFront0 && inFront1 != inFront2;
	VS_OUTPUT a = input[2], b = input[0], c = input[1];
	float sa = side[2], sb = side[0], sc = side[1];
	if (lone0) {
		a = input[0];
		b = input[1];
		c = input[2];
		sa = side[0];
		sb = side[1];
		sc = side[2];
	} else if (lone1) {
		a = input[1];
		b = input[2];
		c = input[0];
		sa = side[1];
		sb = side[2];
		sc = side[0];
	}
	const float tb = sa / (sa - sb);
	const float tc = sa / (sa - sc);
	const VS_OUTPUT onAB = ParaboloidPoint(a, b, c, float3(1 - tb, tb, 0), hemisphere, invRadius, true);
	const VS_OUTPUT onAC = ParaboloidPoint(a, b, c, float3(1 - tc, 0, tc), hemisphere, invRadius, true);
	if (sa >= 0) {
		const VS_OUTPUT front = ParaboloidPoint(a, b, c, float3(1, 0, 0), hemisphere, invRadius);
		EmitParaboloidTriangle(front, onAB, onAC, hemisphere, invRadius, stream);
	} else {
		const VS_OUTPUT frontB = ParaboloidPoint(a, b, c, float3(0, 1, 0), hemisphere, invRadius);
		const VS_OUTPUT frontC = ParaboloidPoint(a, b, c, float3(0, 0, 1), hemisphere, invRadius);
		EmitParaboloidTriangle(onAB, frontB, frontC, hemisphere, invRadius, stream);
		EmitParaboloidTriangle(onAB, frontC, onAC, hemisphere, invRadius, stream);
	}
}
#endif
