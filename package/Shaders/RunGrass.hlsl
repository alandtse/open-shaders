// SPDX-License-Identifier: MIT AND (LicenseRef-GPL-3.0-with-Modding-Exception WITH GPL-3.0-linking-source-exception)
// Original code Copyright (c) 2022 Ilya Perapechka (MIT), modifications GPL-3.0 with Modding Exception (see EXCEPTIONS.md)

#define PHYSSKY_CACHED_DIRLIGHT_TR

// Native draws evaluate instance lighting per vertex.
#if defined(VSHADER) && !defined(RENDER_DEPTH)
#	define GRASS_INSTANCE_LIGHTING
#	define VERTEX_LIGHTING
#endif

#include "Common/Color.hlsli"
#include "Common/ColorManagement.hlsli"
#include "Common/FrameBuffer.hlsli"
#include "Common/GBuffer.hlsli"
#include "Common/GrassWind.hlsli"
#include "Common/LightDisk.hlsli"
#include "Common/LightingCommon.hlsli"
#include "Common/Math.hlsli"
#include "Common/MotionBlur.hlsli"
#include "Common/NeuralRenderingCategory.hlsli"
#include "Common/Permutation.hlsli"
#include "Common/PreExposure.hlsli"
#include "Common/Random.hlsli"
#include "Common/ReverseZ.hlsli"
#include "Common/SharedData.hlsli"
#include "Common/VegetationMotion.hlsli"
#include "Common/WaterHeight.hlsli"

#define DEFERRED

#ifdef GRASS_LIGHTING
#	define GRASS
#endif  // GRASS_LIGHTING

// Instance lighting needs neither ambient cubemap.
#if defined(VSHADER)
#	undef DYNAMIC_CUBEMAPS
#endif

#if !defined(DYNAMIC_CUBEMAPS) && defined(IBL)
#	undef IBL
#endif

#include "Common/GrassInstance.hlsli"

#if defined(VSHADER)
struct VS_INPUT
{
	float4 Position: POSITION0;
	float2 TexCoord: TEXCOORD0;
	float4 Normal: NORMAL0;
	float4 Color: COLOR0;
	float4 InstanceData1: TEXCOORD4;
	float4 InstanceData2: TEXCOORD5;
	float4 InstanceData3: TEXCOORD6;
	float4 InstanceData4: TEXCOORD7;
#	ifdef VR
	uint InstanceID: SV_INSTANCEID;
#	endif  // VR
};
#endif

struct VS_OUTPUT
{
	float4 HPosition: SV_POSITION0;
	float2 TexCoord: TEXCOORD0;
#if defined(RENDER_DEPTH)
	float Fade: TEXCOORD2;
#	ifndef GRASS_OPTIMIZATIONS
	float2 Depth: TEXCOORD4;
#	endif
#else
	// Fade shares the otherwise unused color alpha component.
	float4 Color: COLOR0;
	float3 WorldPosition: POSITION1;
	float3 PreviousWorldPosition: POSITION2;
#	ifdef GRASS_LIGHTING
	float4 VertexNormal: POSITION4;
	// Unnormalized clump direction for rounded shading; w carries the vertex color alpha.
	float4 ClumpNormal: POSITION5;
#	else
	float DirLightAngle: TEXCOORD1;
#		ifndef GRASS_OPTIMIZATIONS
	// Use the engine's view transform when reconstructing geometric normals.
	float3 ViewSpacePosition: TEXCOORD3;
#		endif
#	endif
	float4 DirLightAndSkyVis: TEXCOORD5;
#	if defined(SKYLIGHTING)
	float4 SkylightingSH: TEXCOORD7;
#	endif
#endif
#ifdef GRASS_OPTIMIZATIONS
#	if defined(RENDER_DEPTH)
	nointerpolation float IsComplex: TEXCOORD8;
#	elif defined(TRUE_PBR)
	nointerpolation float2 GrassMeta: TEXCOORD8;
#	else
	// x = IsFar, y = LOD brightness, z = IsComplex.
	nointerpolation float3 GrassMeta: TEXCOORD8;
#	endif
#endif
#ifdef VR
	float ClipDistance: SV_ClipDistance0;
	float CullDistance: SV_CullDistance0;
#endif  // VR
};

// Constant Buffers (Flat and VR)
cbuffer PerGeometry : register(b2)
{
#if !defined(VR)
	row_major float4x4 WorldViewProj[1] : packoffset(c0);
	row_major float4x4 WorldView[1] : packoffset(c4);
	row_major float4x4 World[1] : packoffset(c8);
	row_major float4x4 PreviousWorld[1] : packoffset(c12);
	float4 FogNearColor : packoffset(c16);
	float3 WindVector : packoffset(c17);
	float WindTimer : packoffset(c17.w);
	float3 DirLightDirection : packoffset(c18);
	float PreviousWindTimer : packoffset(c18.w);
	float3 DirLightColor : packoffset(c19);
	float AlphaParam1 : packoffset(c19.w);
	float3 AmbientColor : packoffset(c20);
	float AlphaParam2 : packoffset(c20.w);
	float3 ScaleMask : packoffset(c21);
	float ShadowClampValue : packoffset(c21.w);
#else
	row_major float4x4 WorldViewProj[2] : packoffset(c0);
	row_major float4x4 WorldView[2] : packoffset(c8);
	row_major float4x4 World[2] : packoffset(c16);
	row_major float4x4 PreviousWorld[2] : packoffset(c24);
	float4 FogNearColor : packoffset(c32);
	float3 WindVector : packoffset(c33);
	float WindTimer : packoffset(c33.w);
	float3 DirLightDirection : packoffset(c34);
	float PreviousWindTimer : packoffset(c34.w);
	float3 DirLightColor : packoffset(c35);
	float AlphaParam1 : packoffset(c35.w);
	float3 AmbientColor : packoffset(c36);
	float AlphaParam2 : packoffset(c36.w);
	float3 ScaleMask : packoffset(c37);
	float ShadowClampValue : packoffset(c37.w);
#endif  // !VR
}

#ifdef VSHADER

#	include "Common/GrassWindResponse.hlsli"

#	ifdef GRASS_COLLISION
#		include "GrassCollision\\GrassCollision.hlsli"
#	endif  // GRASS_COLLISION

#	if !defined(RENDER_DEPTH)
float GetLODBrightness(float tier)
{
	const float brightness = tier > 1.5 ? SharedData::grassLightingSettings.FarLODBrightness : SharedData::grassLightingSettings.MidLODBrightness;
	return lerp(1.0, brightness, saturate(tier));
}

float3 GetGrassSunColor()
{
#		if defined(GRASS_LIGHTING)
	float3 sunColor = SharedData::DirLightColor.xyz;
#		else
	// Vanilla grass uses the draw's sun color without the shared weather sunlight scale.
	float3 sunColor = DirLightColor;
	if (ENABLE_LL)
		sunColor = SharedData::DirLightColor.xyz;
#			if defined(PHYSICAL_SKY)
	else if (SharedData::physSkyData.enabled)
		sunColor = SharedData::DirLightColor.xyz;
#			endif
#		endif
	const float llDirLightMult = (ENABLE_LL && !SharedData::linearLightingSettings.isDirLightLinear) ? SharedData::linearLightingSettings.dirLightMult : 1.0;
	return Color::DirectionalLight(sunColor / max(llDirLightMult, 1e-5), SharedData::linearLightingSettings.isDirLightLinear) * llDirLightMult;
}

void ComputeGrassVSLighting(float3 probeNormal, uint eyeIndex, inout VS_OUTPUT vsout)
{
	vsout.DirLightAndSkyVis = float4(GetGrassSunColor() * GrassInstance::GetSunAttenuation(vsout.WorldPosition, FrameBuffer::CameraPosAdjust[eyeIndex].xyz, eyeIndex), 1.0);
#		if defined(SKYLIGHTING)
	const float3 positionMSSkylight = vsout.WorldPosition + FrameBuffer::CameraPosAdjust[eyeIndex].xyz - FrameBuffer::CameraPosAdjust[0].xyz;
	float skylightingShadowVisibility;
	vsout.SkylightingSH = GrassInstance::SampleSkylighting(positionMSSkylight, probeNormal, skylightingShadowVisibility);
	vsout.DirLightAndSkyVis.w = skylightingShadowVisibility;
#		endif
}
#	endif

#	ifdef GRASS_OPTIMIZATIONS
// Culling writes one GrassInstance record for each visible instance.
ByteAddressBuffer InstanceRecords : register(t2);
#		if !defined(RENDER_DEPTH) && defined(SKYLIGHTING)
ByteAddressBuffer InstanceLightingRecords : register(t6);
#		endif
#		if !defined(TRUE_PBR)
// Cached normal length from the texture's complex-grass test.
StructuredBuffer<float> GrassTextureNormalLength : register(t5);
#		endif

// Field offsets must match CullBucketCB.
cbuffer GrassBucket : register(b10)
{
	uint GrassBucketGroupCount : packoffset(c0.x);
	uint GrassOutputOffset : packoffset(c1.y);
	float GrassComplexThreshold : packoffset(c3.z);
	float3 GrassCanopyHeights : packoffset(c5);
	// Reciprocal sway cap height per LOD tier, or 0 for no cap.
	float3 GrassSwayRcpHeights : packoffset(c6);
	uint GrassOutputReversed : packoffset(c6.w);
};

cbuffer GrassOptimizationsEyeCB : register(b9)
{
	uint CurrentEyeIndex;
	uint EyeSlotBase;
	float2 _padEye;
}
#	endif

// The engine selects each instance's fade from cb8 using the index in cb7.
cbuffer cb7 : register(b7)
{
	float4 cb7[1];
}

cbuffer cb8 : register(b8)
{
	float4 cb8[240];
}

#	ifdef GRASS_LIGHTING
// The bounds fallback marks the canopy fully exposed.
float GetCanopyHeight(VS_INPUT input, float canopyHeight)
{
	return canopyHeight < 0.0 ? 1.0 : saturate(input.Position.z / max(canopyHeight, 1.0));
}

// A pivot below the root gives the clump a dome-shaped normal field.
float3 GetClumpNormal(VS_INPUT input, float3x3 world3x3, float canopyHeight)
{
	return mul(world3x3, input.Position.xyz + float3(0, 0, 0.5 * max(abs(canopyHeight), 1.0)));
}

float4 GetMSPosition(VS_INPUT input, float3x3 world3x3)
#	else
float4 GetMSPosition(VS_INPUT input)
#	endif
{
	float3 inputPosition = input.Position.xyz * (input.InstanceData4.yyy * ScaleMask.xyz + float3(1, 1, 1));

#	ifdef GRASS_LIGHTING
	float3 transformedPosition = mul(world3x3, inputPosition);
	float4 msPosition;
	msPosition.xyz = input.InstanceData1.xyz + transformedPosition;
#	else
	float3 instancePosition;
	instancePosition.z = dot(
		float3(input.InstanceData4.x, input.InstanceData2.w, input.InstanceData3.w), inputPosition);
	instancePosition.x = dot(input.InstanceData2.xyz, inputPosition);
	instancePosition.y = dot(input.InstanceData3.xyz, inputPosition);

	float4 msPosition;
	msPosition.xyz = input.InstanceData1.xyz + instancePosition;
#	endif
	msPosition.w = 1;

	return msPosition;
}

// Engine draws use the instance stream and PerGeometry transforms.
VS_OUTPUT VanillaVertex(VS_INPUT input)
{
	VS_OUTPUT vsout = (VS_OUTPUT)0;

	uint eyeIndex = Stereo::GetEyeIndexVS(
#	if defined(VR)
		input.InstanceID
#	endif  // VR
	);

#	ifdef GRASS_LIGHTING
	float3x3 world3x3 = float3x3(input.InstanceData2.xyz, input.InstanceData3.xyz, float3(input.InstanceData4.x, input.InstanceData2.w, input.InstanceData3.w));
	float4 msPosition = GetMSPosition(input, world3x3);
#	else
	float4 msPosition = GetMSPosition(input);
#	endif

	float3 rootWorldPosition = mul(World[eyeIndex], float4(input.InstanceData1.xyz, 1.0)).xyz +
	                           FrameBuffer::CameraPosAdjust[eyeIndex].xyz;
	float3 previousRootWorldPosition = mul(PreviousWorld[eyeIndex], float4(input.InstanceData1.xyz, 1.0)).xyz +
	                                   FrameBuffer::CameraPreviousPosAdjust[eyeIndex].xyz;
	float4 currentResponse, previousResponse;
	float2 flutter;
	GrassWindResponse::Sample(input.InstanceData1.xy, rootWorldPosition.xy, previousRootWorldPosition.xy,
		World[eyeIndex], PreviousWorld[eyeIndex], WindTimer, PreviousWindTimer,
		WaterHeight::IsBelowSurface(rootWorldPosition - FrameBuffer::CameraPosAdjust[eyeIndex].xyz, eyeIndex),
		currentResponse, previousResponse, flutter);
	float3 bendAxis, previousBendAxis;
	float bendAngle, previousBendAngle;
	float4 previousMsPosition = msPosition;
	const float bladeReach = length(msPosition.xyz - input.InstanceData1.xyz);
	msPosition.xyz += GrassWind::ApplyResponse(input.Color.w, input.Color.w, WindVector, msPosition.z, input.InstanceData1.z, bladeReach,
		currentResponse, flutter.x, bendAxis, bendAngle);
	previousMsPosition.xyz += GrassWind::ApplyResponse(input.Color.w, input.Color.w, WindVector, previousMsPosition.z, input.InstanceData1.z, bladeReach,
		previousResponse, flutter.y, previousBendAxis, previousBendAngle);

#	ifdef GRASS_COLLISION
	float3 displacement, previousDisplacement, collisionBendAxis;
	float collisionBendAngle;
	GrassCollision::ApplyDeformation(input, msPosition.xyz, previousMsPosition.xyz,
		displacement, previousDisplacement, collisionBendAxis, collisionBendAngle);
	msPosition.xyz += displacement;
	previousMsPosition.xyz += previousDisplacement;
#	endif

	float4 projSpacePosition = mul(WorldViewProj[eyeIndex], msPosition);
#	if !defined(VR)
	vsout.HPosition = projSpacePosition;
#	endif  // !VR
	vsout.TexCoord = input.TexCoord.xy;

#	ifdef GRASS_OPTIMIZATIONS
	// Grass Optimizations skips the engine's fade-buffer upload.
	float perInstanceFade = 1.0;
#	else
	float perInstanceFade = dot(cb8[(asuint(cb7[0].x) >> 2)].xyzw, Math::IdentityMatrix[(asint(cb7[0].x) & 3)].xyzw);
#	endif
#	if defined(VR)
	float distanceFade = 1 - saturate((length(mul(World[0], msPosition).xyz) - AlphaParam1) / AlphaParam2);
#	else
	float distanceFade = 1 - saturate((length(FrameBuffer::ToStandardClip(projSpacePosition)) - AlphaParam1) / AlphaParam2);
#	endif

#	if defined(RENDER_DEPTH)
#		ifndef GRASS_OPTIMIZATIONS
	vsout.Depth = projSpacePosition.zw;
#		endif
	vsout.Fade = distanceFade * perInstanceFade;
#	else
	vsout.Color = float4(input.Color.xyz, distanceFade * perInstanceFade);
	vsout.WorldPosition = mul(World[eyeIndex], msPosition).xyz;

	vsout.PreviousWorldPosition = mul(PreviousWorld[eyeIndex], previousMsPosition).xyz;

#		ifdef GRASS_LIGHTING
	// Vertex normal needs to be transformed to world-space for lighting calculations.
	vsout.VertexNormal.xyz = GrassWind::RotateVector(
		mul(world3x3, input.Normal.xyz * 2.0 - 1.0), bendAxis, bendAngle);
#			ifdef GRASS_COLLISION
	vsout.VertexNormal.xyz = GrassWind::RotateVector(
		vsout.VertexNormal.xyz, collisionBendAxis, collisionBendAngle);
#			endif
	vsout.VertexNormal.w = GetCanopyHeight(input, Permutation::GrassCanopyHeight);
	vsout.ClumpNormal.xyz = GetClumpNormal(input, world3x3, Permutation::GrassCanopyHeight);
	vsout.ClumpNormal.w = input.Color.w;
	vsout.ClumpNormal.xyz = GrassWind::RotateVector(vsout.ClumpNormal.xyz, bendAxis, bendAngle);
#			ifdef GRASS_COLLISION
	vsout.ClumpNormal.xyz = GrassWind::RotateVector(vsout.ClumpNormal.xyz, collisionBendAxis, collisionBendAngle);
#			endif
#		else
	float3 instanceNormal = float3(input.InstanceData2.z, input.InstanceData3.zw);
	vsout.DirLightAngle = dot(DirLightDirection.xyz, instanceNormal);
#			ifndef GRASS_OPTIMIZATIONS
	vsout.ViewSpacePosition = mul(WorldView[eyeIndex], msPosition).xyz;
#			endif
#		endif
#		ifdef GRASS_LIGHTING
	ComputeGrassVSLighting(normalize(vsout.VertexNormal.xyz), eyeIndex, vsout);
#		else
	ComputeGrassVSLighting(normalize(instanceNormal), eyeIndex, vsout);
#		endif
#	endif

#	if defined(VR)
	Stereo::VR_OUTPUT VRout = Stereo::GetVRVSOutput(projSpacePosition, eyeIndex);
	vsout.HPosition = VRout.VRPosition;
	vsout.ClipDistance.x = VRout.ClipDistance;
	vsout.CullDistance.x = VRout.CullDistance;
#	endif  // VR

#	ifdef GRASS_OPTIMIZATIONS
	// A negative IsComplex makes the pixel shader classify the texture.
#		if defined(RENDER_DEPTH)
	vsout.IsComplex = -1.0;
#		elif defined(TRUE_PBR)
	vsout.GrassMeta = float2(0.0, 1.0);
#		else
	vsout.GrassMeta = float3(0.0, 1.0, -1.0);
#		endif
#	endif
	return vsout;
}

#	ifdef GRASS_OPTIMIZATIONS
// Decode cull records into the engine's per-instance vertex inputs.
VS_OUTPUT main(VS_INPUT input, uint instanceID : SV_InstanceID)
{
	[branch] if (GrassBucketGroupCount == GrassInstance::VanillaDrawMarker) return VanillaVertex(input);

	VS_OUTPUT vsout = (VS_OUTPUT)0;

	const uint firstRecord = GrassOutputOffset + EyeSlotBase;
	const uint recordIndex = GrassOutputReversed ? firstRecord - instanceID : firstRecord + instanceID;
	const uint byteOffset = recordIndex * GrassInstance::RecordStride;
	const uint4 record0 = InstanceRecords.Load4(byteOffset);
	const uint4 record1 = InstanceRecords.Load4(byteOffset + 16);
	const uint4 windRecord = InstanceRecords.Load4(byteOffset + 32);
	const float2 flutter = GrassInstance::UnpackRecordHalf2(record1.z);

	float fade, sizeVariance;
	uint flags;
	GrassInstance::UnpackMeta(record0.w, fade, flags, sizeVariance);
	const uint lodTier = flags >> GrassInstance::FlagTierShift;
	const float3x3 world3x3 = GrassInstance::GetRotationMatrix(GrassInstance::UnpackRotation(record1.xy));
	// Positions stay relative to the instance root until the camera offset is added, which keeps their precision far from the origin.
	const float3 world = asfloat(record0.xyz);
	input.InstanceData1 = 0.0;
	input.InstanceData2 = float4(world3x3[0], world3x3[2].y);
	input.InstanceData3 = float4(world3x3[1], world3x3[2].z);
	input.InstanceData4 = float4(world3x3[2].x, sizeVariance, 0.0, 0.0);

#		if !defined(TRUE_PBR)
	const float normalLength = GrassTextureNormalLength[0];
	const float isComplex = normalLength > 0.0 ? (float)(abs(normalLength - 1.0) < GrassComplexThreshold) : -1.0;
#		endif
	vsout.TexCoord = input.TexCoord.xy;

	// The color pass tests for equal depth, so both passes must round the position the same way.
#		ifdef GRASS_LIGHTING
	precise float4 msPosition = GetMSPosition(input, world3x3);
#		else
	precise float4 msPosition = GetMSPosition(input);
#		endif

	const float bladeReach = length(msPosition.xyz);
	// Capping flutter by height keeps the base planted on meshes with vertex alpha near the ground.
	const float swayRcpHeight = GrassSwayRcpHeights[lodTier];
	const float flutterWeight = swayRcpHeight > 0.0 ? min(input.Color.w, sqrt(saturate(input.Position.z * swayRcpHeight))) : input.Color.w;
	float3 bendAxis, previousBendAxis;
	float bendAngle, previousBendAngle;
	float4 previousMsPosition = msPosition;
	msPosition.xyz += GrassWind::ApplyResponse(input.Color.w, flutterWeight, WindVector, msPosition.z, 0.0, bladeReach,
		GrassInstance::UnpackRecordHalf4(windRecord.xy), flutter.x, bendAxis, bendAngle);
#		if !defined(RENDER_DEPTH)
	previousMsPosition.xyz += GrassWind::ApplyResponse(input.Color.w, flutterWeight, WindVector, previousMsPosition.z, 0.0, bladeReach,
		GrassInstance::UnpackRecordHalf4(windRecord.zw), flutter.y, previousBendAxis, previousBendAngle);
#		endif

#		ifdef GRASS_COLLISION
	float3 collisionBendAxis;
	float collisionBendAngle;
	float3 displacement, previousDisplacement;
	const uint4 collisionRecord = InstanceRecords.Load4(byteOffset + 48);
	GrassCollision::ApplySampledDeformation(
		input, msPosition.xyz, previousMsPosition.xyz, 0.0,
		GrassInstance::UnpackRecordHalf4(collisionRecord.xy), GrassInstance::UnpackRecordHalf4(collisionRecord.zw),
		Math::IdentityMatrix, Math::IdentityMatrix,
		displacement, previousDisplacement, collisionBendAxis, collisionBendAngle);
	msPosition.xyz += displacement;
#			if !defined(RENDER_DEPTH)
	previousMsPosition.xyz += previousDisplacement;
#			endif
#		endif

	precise float3 eyeRel = world - FrameBuffer::CameraPosAdjust[CurrentEyeIndex].xyz + msPosition.xyz;
	precise float4 projSpacePosition = mul(FrameBuffer::CameraViewProj[CurrentEyeIndex], float4(eyeRel, 1.0));
#		if !defined(VR)
	vsout.HPosition = projSpacePosition;
#		endif  // !VR

#		if defined(RENDER_DEPTH)
	vsout.Fade = fade;
	vsout.IsComplex = isComplex;
#		else
	vsout.Color = float4(input.Color.xyz, fade);
#			ifndef GRASS_LIGHTING
	float3 instanceNormal = float3(input.InstanceData2.z, input.InstanceData3.zw);
	vsout.DirLightAngle = dot(DirLightDirection.xyz, instanceNormal);
#			endif
	vsout.WorldPosition = eyeRel;
	vsout.PreviousWorldPosition = world - FrameBuffer::CameraPreviousPosAdjust[CurrentEyeIndex].xyz + previousMsPosition.xyz;
	const float isFar = (flags & GrassInstance::FlagSimpleShading) ? 1.0 : 0.0;
	const float lodBrightness = GetLODBrightness((float)lodTier);
#			if defined(TRUE_PBR)
	vsout.GrassMeta = float2(isFar, lodBrightness);
#			else
	vsout.GrassMeta = float3(isFar, lodBrightness, isComplex);
#			endif
#			if defined(SKYLIGHTING)
	const uint2 packedSH = InstanceLightingRecords.Load2(recordIndex * GrassInstance::LightingStride);
#			else
	const uint2 packedSH = uint2(0, 0);
#			endif
	const GrassInstance::InstanceLighting instanceLighting = GrassInstance::UnpackLighting(uint3(record1.w, packedSH));
	vsout.DirLightAndSkyVis = float4(GetGrassSunColor() * instanceLighting.sunAttenuation, instanceLighting.skylightingShadowVisibility);
#			if defined(SKYLIGHTING)
	vsout.SkylightingSH = instanceLighting.skylightingSH;
#			endif
#			ifdef GRASS_LIGHTING
	vsout.VertexNormal.xyz = GrassWind::RotateVector(
		mul(world3x3, input.Normal.xyz * 2.0 - 1.0), bendAxis, bendAngle);
#				ifdef GRASS_COLLISION
	vsout.VertexNormal.xyz = GrassWind::RotateVector(
		vsout.VertexNormal.xyz, collisionBendAxis, collisionBendAngle);
#				endif
	const float canopyHeight = GrassCanopyHeights[lodTier];
	vsout.VertexNormal.w = GetCanopyHeight(input, canopyHeight);
	vsout.ClumpNormal.xyz = GetClumpNormal(input, world3x3, canopyHeight);
	vsout.ClumpNormal.w = input.Color.w;
	vsout.ClumpNormal.xyz = GrassWind::RotateVector(vsout.ClumpNormal.xyz, bendAxis, bendAngle);
#				ifdef GRASS_COLLISION
	vsout.ClumpNormal.xyz = GrassWind::RotateVector(vsout.ClumpNormal.xyz, collisionBendAxis, collisionBendAngle);
#				endif
#			endif
#		endif

#		if defined(VR)
	Stereo::VR_OUTPUT VRout = Stereo::GetVRVSOutput(projSpacePosition, CurrentEyeIndex);
	vsout.HPosition = VRout.VRPosition;
	vsout.ClipDistance.x = VRout.ClipDistance;
	vsout.CullDistance.x = VRout.CullDistance;
#		endif  // VR

	return vsout;
}
#	else  // GRASS_OPTIMIZATIONS

VS_OUTPUT main(VS_INPUT input)
{
	return VanillaVertex(input);
}

#	endif  // GRASS_OPTIMIZATIONS

#endif  // VSHADER

typedef VS_OUTPUT PS_INPUT;

#ifdef GRASS_LIGHTING
struct PS_OUTPUT
{
#	if defined(RENDER_DEPTH)
	float4 PS: SV_Target0;
#	else
	float4 Diffuse: SV_Target0;
	float4 MotionVectors: SV_Target1;
	float4 NormalGlossiness: SV_Target2;
	float4 Albedo: SV_Target3;
	float4 Specular: SV_Target4;
	float4 Reflectance: SV_Target5;
	float4 Masks: SV_Target6;
	float4 Masks2: SV_Target7;
#	endif  // RENDER_DEPTH
};
#else
struct PS_OUTPUT
{
#	if defined(RENDER_DEPTH)
	float4 PS: SV_Target0;
#	else
	float4 Diffuse: SV_Target0;
	float4 MotionVectors: SV_Target1;
	float4 Normal: SV_Target2;
	float4 Albedo: SV_Target3;
	float4 Masks: SV_Target6;
	float4 Masks2: SV_Target7;
#	endif
};
#endif

#ifdef PSHADER
SamplerState SampBaseSampler : register(s0);
SamplerState SampShadowMaskSampler : register(s1);
#	if defined(GRASS_LIGHTING) && defined(TRUE_PBR)
SamplerState SampNormalSampler : register(s2);
SamplerState SampRMAOSSampler : register(s3);
SamplerState SampSubsurfaceSampler : register(s4);
SamplerState SampFuzzSampler : register(s5);
SamplerState SampEmissiveSampler : register(s6);
#	endif

Texture2D<float4> TexBaseSampler : register(t0);
Texture2D<float4> TexShadowMaskSampler : register(t1);
#	if defined(GRASS_LIGHTING) && defined(TRUE_PBR)
Texture2D<float4> TexNormalSampler : register(t2);
Texture2D<float4> TexRMAOSSampler : register(t3);
// Texture-set slot 8 (featuresTexture0): sRGB subsurface color in RGB, linear opacity in alpha.
Texture2D<float4> TexSubsurfaceSampler : register(t4);
// Texture-set slot 7 (featuresTexture1): sRGB fuzz color in RGB, linear weight in alpha.
Texture2D<float4> TexFuzzSampler : register(t5);
// Texture-set slot 3: linear emissive color in RGB.
Texture2D<float4> TexEmissiveSampler : register(t6);
// Texture-set slot 4: linear displacement height in red.
Texture2D<float4> TexDisplacementSampler : register(t7);
#	endif

cbuffer PerFrame : register(b0)
{
	float4 cb0_1[2] : packoffset(c0);
	float4 VPOSOffset : packoffset(c2);
	float4 cb0_2[7] : packoffset(c3);
}

#	if !defined(VR)
cbuffer AlphaTestRefCB : register(b11)
{
	float AlphaTestRefRS : packoffset(c0);
}
#	endif  // !VR

#	if !defined(RENDER_DEPTH)
bool IsFullShading(PS_INPUT input)
{
#		if defined(GRASS_SIMPLE_SHADING)
	return false;
#		elif defined(GRASS_OPTIMIZATIONS)
	return input.GrassMeta.x <= 0.5;
#		else
	return true;
#		endif
}
#	endif

#	if defined(SCREEN_SPACE_SHADOWS)
#		include "ScreenSpaceShadows/ScreenSpaceShadows.hlsli"
#	endif

// ShadowSampling.hlsli must be included before LightLimitFix.hlsli because
// LightLimitFix.hlsli references DirectionalShadowLightData / DirectionalShadowLights
// which are declared in ShadowSampling.hlsli.
#	define LinearSampler SampBaseSampler
#	include "Common/ShadowSampling.hlsli"

#	if defined(LIGHT_LIMIT_FIX)
#		include "LightLimitFix/LightLimitFix.hlsli"

// Keep the full cluster count for LLFDEBUG, even where no lamp light reaches the grass.
uint GrassLampCount(uint count, float3 visibility)
{
#		if defined(RAYTRACED_ILLUMINATION)
	return any(visibility) ? count : 0u;
#		else
	return count;
#		endif
}
#	endif

#	include "Common/DirectionalShadow.hlsli"

#	define SampColorSampler SampBaseSampler

#	if defined(SKYLIGHTING)
#		define SKYLIGHTING_SHADOW_VIS
#	endif

#	if defined(DYNAMIC_CUBEMAPS)
#		include "DynamicCubemaps/DynamicCubemaps.hlsli"
#	endif

#	if defined(SKYLIGHTING)
#		include "Skylighting/Skylighting.hlsli"
#	endif

#	if defined(IBL)
#		include "IBL/IBL.hlsli"
#	endif

#	if defined(WATER_EFFECTS)
#		include "WaterEffects/WaterCaustics.hlsli"
#	endif

#	if defined(EXP_HEIGHT_FOG)
#		include "ExponentialHeightFog/ExponentialHeightFog.hlsli"
#	endif

#	if defined(PHYSICAL_SKY)
#		include "PhysicalSky/Common.hlsli"
#	endif

#	if defined(SNOW_COVER)
#		define BASIC_SNOW_COVER
#		define SampColorSampler SampBaseSampler
#		include "SnowCover/SnowCover.hlsli"
#	endif

#	ifdef GRASS_LIGHTING
#		if defined(TRUE_PBR)
cbuffer PerMaterial : register(b1)
{
	uint PBRFlags : packoffset(c0.x);
	float3 PBRParams1 : packoffset(c0.y);  // roughness scale, specular level, emissive scale
	float4 PBRParams2 : packoffset(c1);    // subsurface color, subsurface opacity
	float4 PBRParams3 : packoffset(c2);    // fuzz color, fuzz weight
	float4 PBRParams4 : packoffset(c3);    // subsurface balance, front/back specular weights, back roughness scale
	float4 PBRParams5 : packoffset(c4);    // fuzz roughness (negative uses base roughness), displacement scale
};

#		endif
#		include "Common/LightingEval.hlsli"
#		include "GrassLighting/GrassLighting.hlsli"

#		if defined(WETNESS_EFFECTS)
#			include "WetnessEffects/WetnessEffects.hlsli"

/** @brief Rain wetness override. Distant grass uses it to skip splashes. */
float GetGrassRainWetness(float3 vertexNormal)
{
#			if defined(GRASS_SIMPLE_SHADING)
	return max(0.0, SharedData::wetnessEffectsSettings.Wetness * saturate(max(SharedData::wetnessEffectsSettings.MinRainWetness, vertexNormal.z)) * SharedData::wetnessEffectsSettings.MaxRainWetness);
#			else
	return -1.0;
#			endif
}
#		endif

#		if defined(TRUE_PBR)
PS_OUTPUT main(PS_INPUT input, bool frontFace : SV_IsFrontFace)
{
	PS_OUTPUT psout = (PS_OUTPUT)0;
#			if defined(RENDER_DEPTH)
	float diffuseAlpha = input.Fade * TexBaseSampler.SampleBias(SampBaseSampler, input.TexCoord.xy, SharedData::MipBias).w;
#			elif defined(DO_ALPHA_TEST)
	// Match the depth pass's UVs and mip selection before applying parallax.
	float4 baseColor = TexBaseSampler.SampleBias(SampBaseSampler, input.TexCoord.xy, SharedData::MipBias);
	float diffuseAlpha = input.Color.w * baseColor.w;
#			endif
#			if defined(RENDER_DEPTH) || defined(DO_ALPHA_TEST)
	if ((diffuseAlpha - AlphaTestRefRS) < 0)
		discard;
#			endif
#			if defined(RENDER_DEPTH)
#				ifdef GRASS_OPTIMIZATIONS
	psout.PS.xyz = input.HPosition.zzz;
#				else
	psout.PS.xyz = input.Depth.xxx / input.Depth.yyy;
#				endif
	psout.PS.w = diffuseAlpha;
	return psout;
#			else
	uint eyeIndex = Stereo::GetEyeIndexPS(input.HPosition, VPOSOffset);
	psout.MotionVectors = float4(MotionBlur::GetSSMotionVector(float4(input.WorldPosition, 1), float4(input.PreviousWorldPosition, 1), eyeIndex), 0, 1);

	float3 viewDirection = -normalize(input.WorldPosition.xyz);
	float3 vertexNormal = normalize(input.VertexNormal.xyz);
	float3 clumpNormal = normalize(input.ClumpNormal.xyz);
	float3 faceNormal = PBR::GetThinSurfaceFaceNormal(input.WorldPosition.xyz, viewDirection, vertexNormal);
	const bool sphereNormal = (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::GrassSphereNormal) != 0;
	// Winding keeps sidedness constant across interpolated blade normals.
	if (!sphereNormal && !frontFace)
		vertexNormal = -vertexNormal;

	const bool pbrDetail = IsFullShading(input);
	float2 uv = input.TexCoord.xy;
	float3 normal = vertexNormal;
	float4 rawRMAOS = float4(1, 0, 1, 0);
#				ifdef GRASS_OPTIMIZATIONS
	[branch] if (pbrDetail)
#				else
	if (pbrDetail)
#				endif
	{
#				if defined(EXTENDED_MATERIALS) && !defined(GRASS_PBR_NO_DISPLACEMENT)
		[branch] if (SharedData::extendedMaterialSettings.EnableParallax && PBRParams5.y > 0.0 &&
					 (PBRFlags & PBR::Flags::HasDisplacement) != 0)
		{
			// Offset UVs in the model's plane and limit the shift at grazing angles.
			float3 viewDirTS = mul(GrassLighting::CalculateTBN(faceNormal, -input.WorldPosition.xyz, uv), viewDirection);
			float heightOffset = TexDisplacementSampler.SampleBias(SampNormalSampler, uv, SharedData::MipBias).r - 0.5;
			float2 parallaxUV = uv + viewDirTS.xy * (0.02 * PBRParams5.y * heightOffset / lerp(0.3, 1.0, saturate(viewDirTS.z)));

#					if defined(DO_ALPHA_TEST)
			// Keep the original shading UVs when the offset crosses the cutout.
			float4 parallaxColor = TexBaseSampler.SampleBias(SampBaseSampler, parallaxUV, SharedData::MipBias);
			bool insideCutout = input.Color.w * parallaxColor.w >= AlphaTestRefRS;

			parallaxUV = insideCutout ? parallaxUV : uv;
			baseColor.xyz = insideCutout ? parallaxColor.xyz : baseColor.xyz;
#					endif

			uv = parallaxUV;
		}
#				endif
		float4 normalSample = TexNormalSampler.SampleBias(SampNormalSampler, uv, SharedData::MipBias);
		float3x3 tbn = GrassLighting::CalculateTBN(vertexNormal, -input.WorldPosition.xyz, input.TexCoord.xy);
		normal = normalize(mul(GrassLighting::TransformNormal(Math::ReconstructTwoChannelNormal(normalSample.xyz)), tbn));

		rawRMAOS = TexRMAOSSampler.SampleBias(SampRMAOSSampler, uv, SharedData::MipBias) *
		           float4(PBRParams1.x, 1, 1, PBRParams1.y);
	}
#				ifndef DO_ALPHA_TEST
	float4 baseColor = TexBaseSampler.SampleBias(SampBaseSampler, uv, SharedData::MipBias);
#				endif
	baseColor.xyz = Color::Diffuse(baseColor.xyz);

	if (SharedData::lodBlendingSettings.DisableTerrainVertexColors)
		input.Color.xyz = 1;

	float grassBrightness = 1.0;
	if (SharedData::grassLightingSettings.OverrideComplexGrassSettings)
		grassBrightness *= SharedData::grassLightingSettings.BasicGrassBrightness;

#				ifdef GRASS_OPTIMIZATIONS
	grassBrightness *= input.GrassMeta.y;
#				endif
	baseColor.xyz *= grassBrightness;

	// Blend clump shading after constructing the normal-map basis.
	if (!sphereNormal) {
		normal = GrassLighting::GetClumpBlendedNormal(normal, clumpNormal);
	}

	MaterialProperties material = (MaterialProperties)0;
	material.ThinSurfaceSpecularWeight = SharedData::grassLightingSettings.EnableNewLightingModel ? saturate(frontFace ? PBRParams4.y : PBRParams4.z) : 1.0;
	material.Roughness = clamp(rawRMAOS.x * (frontFace || !SharedData::grassLightingSettings.EnableNewLightingModel ? 1.0f : PBRParams4.w), PBR::Constants::MinRoughness, PBR::Constants::MaxRoughness);
	material.Metallic = saturate(rawRMAOS.y);
	material.AO = rawRMAOS.z;

	float vertexAO = max(max(input.Color.r, input.Color.g), input.Color.b);
	float3 vertexColor = Color::AuthoredColor(input.Color.xyz / max(vertexAO, EPSILON_DIVISION));
	material.BaseColor = baseColor.xyz * vertexColor;
	material.F0 = lerp(saturate(rawRMAOS.w), material.BaseColor, material.Metallic);
	material.BaseColor *= 1 - material.Metallic;
	material.Thickness = 1.0f;
	[branch] if (!SharedData::grassLightingSettings.EnableNewLightingModel || (PBRFlags & PBR::Flags::Subsurface) != 0)
	{
		material.SubsurfaceColor = PBRParams2.xyz;
		material.Thickness = PBRParams2.w;
		material.SubsurfaceBalance = PBRParams4.x;
		[branch] if (pbrDetail && (PBRFlags & PBR::Flags::HasFeatureTexture0) != 0)
		{
			float4 subsurface = TexSubsurfaceSampler.SampleBias(SampSubsurfaceSampler, uv, SharedData::MipBias);
			material.SubsurfaceColor *= Color::Diffuse(subsurface.xyz) * grassBrightness;
			material.Thickness *= subsurface.w;
		}
		else if (SharedData::grassLightingSettings.EnableNewLightingModel)
		{
			material.SubsurfaceColor *= material.BaseColor;
		}
	}
#				if !defined(GRASS_PBR_NO_FUZZ)
	const bool fuzzDetail = SharedData::grassLightingSettings.EnableNewLightingModel && pbrDetail;
#				else
	const bool fuzzDetail = false;
#				endif
	[branch] if (fuzzDetail && (PBRFlags & PBR::Flags::Fuzz) != 0)
	{
		material.FuzzColor = Color::GamutTransform(PBRParams3.xyz);
		material.FuzzWeight = PBRParams3.w;
		material.FuzzRoughness = PBRParams5.x;
		[branch] if ((PBRFlags & PBR::Flags::HasFeatureTexture1) != 0)
		{
			float4 fuzz = TexFuzzSampler.SampleBias(SampFuzzSampler, uv, SharedData::MipBias);
			material.FuzzColor *= Color::Diffuse(fuzz.xyz);
			material.FuzzWeight *= fuzz.w;
		}
	}

	const float grassNdotV = clamp(abs(dot(normal, viewDirection)), EPSILON_DOT_CLAMP, 1.0f);
	material.Fuzz = PBR::CreateFuzzLayer(material, grassNdotV, fuzzDetail);
	PBR::CacheFuzzLTC(material.Fuzz, normal, viewDirection, grassNdotV);

	float3 viewPosition = mul(FrameBuffer::CameraView[eyeIndex], float4(input.WorldPosition.xyz, 1)).xyz;
	float2 screenUV = FrameBuffer::ViewToUV(viewPosition, true, eyeIndex);
	float screenNoise = Random::InterleavedGradientNoise(Stereo::EyeStableNoiseCoord(input.HPosition.xy, SharedData::BufferDim.xy), SharedData::FrameCount);
	float3 dirLightColor = input.DirLightAndSkyVis.xyz * ShadowSampling::GetDistantShadow(input.WorldPosition.xyz + FrameBuffer::CameraPosAdjust[eyeIndex].xyz, eyeIndex);
#				if defined(WATER_EFFECTS) || defined(WETNESS_EFFECTS)
	float4 waterData = SharedData::GetWaterData(input.WorldPosition.xyz, eyeIndex);
#				endif
#				if defined(WATER_EFFECTS)
	dirLightColor *= WaterEffects::ComputeCaustics(waterData, input.WorldPosition.xyz, eyeIndex);
#				endif

	float4 shadowColor = TexShadowMaskSampler.Load(int3(input.HPosition.xy, 0));
	float dirDetailedShadow = 1.0;
	float nativeContactWeight = 1.0;
	if (ShadowSampling::HasDirectionalShadows()) {
		float3 worldPositionWS = input.WorldPosition.xyz + FrameBuffer::CameraPosAdjust[eyeIndex].xyz;
		float directionalCoverage;
		dirDetailedShadow = DirectionalShadow::GetSceneDirectionalShadow(input.WorldPosition.xyz, worldPositionWS, eyeIndex, screenNoise, shadowColor.x, directionalCoverage, nativeContactWeight);
		dirLightColor *= DirectLighting::SunTint(worldPositionWS);
	}

	float dirSoftShadow = dirDetailedShadow;
	float skylightingShadowVisibility = input.DirLightAndSkyVis.w;
#				if defined(SKYLIGHTING)
	float3 positionMSSkylight = input.WorldPosition.xyz + FrameBuffer::CameraPosAdjust[eyeIndex].xyz - FrameBuffer::CameraPosAdjust[0].xyz;
	float skylightingFade = Skylighting::GetFadeOutFactor(positionMSSkylight);
	sh2 skylightingSH = input.SkylightingSH;
#					if defined(SKYLIGHTING_SHADOW_VIS)
	if (!SharedData::InInterior)
		dirSoftShadow = min(skylightingShadowVisibility, dirDetailedShadow);
#					endif
#				endif

#				if defined(SNOW_COVER)
	if (SnowCover::IsActive()) {
#					if defined(SKYLIGHTING)
		float snowSkyVisibility = SphericalHarmonics::Unproject(skylightingSH, float3(0, 0, 1));
#					else
		float snowSkyVisibility = 1.0;
#					endif
		SnowCover::ApplyGrassSnow(material.BaseColor, normal, input.WorldPosition.xyz, input.TexCoord.xy, viewPosition.xyz, snowSkyVisibility, false, eyeIndex, TexBaseSampler);
	}
#				endif

#				if defined(WETNESS_EFFECTS)
	float nearFactor = smoothstep(4096.0 * 2.5, 0.0, viewPosition.z);
	float waterHeight = waterData.w;
	float3 wetnessWorldPosition = input.WorldPosition.xyz + FrameBuffer::CameraPosAdjust[eyeIndex].xyz;
#					if defined(SKYLIGHTING)
	float wetnessOcclusion = saturate(SphericalHarmonics::Unproject(skylightingSH, float3(0, 0, 1)));
#					else
	float wetnessOcclusion = 1.0;
#					endif
	WetnessEffects::SurfaceWetnessState wetnessState = WetnessEffects::GetSurfaceWetnessState(input.WorldPosition.xyz, wetnessWorldPosition, wetnessWorldPosition, normal, vertexNormal, waterHeight, wetnessOcclusion, nearFactor, GetGrassRainWetness(vertexNormal), 0.0, false, false, eyeIndex);
#				endif

#				if defined(WETNESS_EFFECTS)
	float wetnessPorosity = 1.0;
	WetnessEffects::ApplySurfaceWetnessAlbedo(material.BaseColor, wetnessState, wetnessPorosity);
#				endif

	float3 wetnessDirectSpecularColor = 0;
	float dirFrontContactShadow = 1.0;
#				if defined(SCREEN_SPACE_SHADOWS)
	if (ShadowSampling::HasDirectionalShadows() && pbrDetail) {
		[branch] if (SharedData::grassLightingSettings.EnableNewLightingModel)
			dirFrontContactShadow = lerp(1.0, ScreenSpaceShadows::GetThinSurfaceScreenSpaceShadow(input.HPosition.xyz, screenUV, screenNoise, dot(faceNormal, SharedData::DirLightDirection.xyz)), nativeContactWeight);
		else
		{
			float2 screenSpaceShadows = lerp(1.0, ScreenSpaceShadows::GetScreenSpaceShadows(input.HPosition.xyz, screenUV, screenNoise), nativeContactWeight);
			dirDetailedShadow *= screenSpaceShadows.x;
			dirSoftShadow *= dot(normal, SharedData::DirLightDirection.xyz) >= 0.0 ? screenSpaceShadows.x : screenSpaceShadows.y;
		}
	}
#				endif  // SCREEN_SPACE_SHADOWS

	float canopyVisibility = GrassLighting::GetCanopyVisibility(input.VertexNormal.w);
	float dirClumpVisibility = canopyVisibility * (sphereNormal ? 1.0 : GrassLighting::GetClumpLightVisibility(clumpNormal, SharedData::DirLightDirection.xyz));
	dirDetailedShadow = ColorManagement::SceneColor::ScaleByLinear(dirDetailedShadow * dirFrontContactShadow, dirClumpVisibility);
	dirSoftShadow = ColorManagement::SceneColor::ScaleByLinear(dirSoftShadow, dirClumpVisibility);

	PBR::ThinSurface grassSurface = (PBR::ThinSurface)0;
	[branch] if (SharedData::grassLightingSettings.EnableNewLightingModel)
		grassSurface = PBR::CreateThinSurface(material, clamp(abs(dot(normal, viewDirection)), EPSILON_DOT_CLAMP, 1.0f), pbrDetail);
	float wrap = saturate(SharedData::grassLightingSettings.PBRWrappedLightingAmount);
	DirectLightingOutput totalLighting = (DirectLightingOutput)0;
	DirectContext dirContext = CreateGrassDirectContext(normal, vertexNormal, viewDirection,
		SharedData::DirLightDirection.xyz, dirLightColor, dirDetailedShadow, dirSoftShadow);
	dirContext.frontTransmissionVisibility = dirFrontContactShadow;
	dirContext.lightDisk = pbrDetail ? LightDisk::DirectionalSource() : float2(0.0, 1.0);
	DirectLightingOutput dirOutput;
	[branch] if (SharedData::grassLightingSettings.EnableNewLightingModel)
		PBR::GetDirectLightInputThinSurface(dirOutput, dirContext, material, grassSurface, pbrDetail, wrap);
	else GrassLighting::GetLegacyPBRDirectLighting(dirOutput, dirContext, material, pbrDetail);
#				if defined(WETNESS_EFFECTS)
	if (pbrDetail)
		dirOutput.transmission *= WetnessEffects::ApplySurfaceWetnessDirectLighting(wetnessState, viewDirection, SharedData::DirLightDirection.xyz, dirLightColor, dirDetailedShadow, dirOutput.diffuse, dirOutput.specular, wetnessDirectSpecularColor, dirContext.lightDisk);
#				endif
	totalLighting.diffuse += dirOutput.diffuse;
	totalLighting.specular += dirOutput.specular;
	totalLighting.transmission += dirOutput.transmission;

#				if defined(LIGHT_LIMIT_FIX)
	uint clusterIndex = 0;
	uint lightCount = 0;
	if (LightLimitFix::GetClusterIndex(screenUV, viewPosition.z, input.WorldPosition.xyz, eyeIndex, clusterIndex)) {
#					if defined(NATIVE_LLF)
		const LightLimitFix::LightGrid clusterGrid = LightLimitFix::GetLightGrid(clusterIndex);
		lightCount = clusterGrid.lightCount;
#					else
		lightCount = LightLimitFix::lightGrid[clusterIndex].lightCount;
#					endif
		if (lightCount) {
#					if defined(NATIVE_LLF)
			uint lightOffset = clusterGrid.offset;
#					else
			uint lightOffset = LightLimitFix::lightGrid[clusterIndex].offset;
#					endif
#					if defined(SCREEN_SPACE_SHADOWS)
			const float localContactVisibility = ScreenSpaceShadows::GetLocalContactShadow(input.HPosition.xy, viewPosition.z, eyeIndex);
#					endif
			const float3 lampVisibility = DirectLighting::LampVisibility(input.WorldPosition.xyz + FrameBuffer::CameraPosAdjust[eyeIndex].xyz);
			const uint lampCount = GrassLampCount(lightCount, lampVisibility);
			[loop] for (uint i = 0; i < lampCount; ++i)
			{
				LightLimitFix::Light light = LightLimitFix::LoadClusterLight(LightLimitFix::GetLightIndex(lightOffset + i), eyeIndex);
				if (LightLimitFix::IsLightIgnoredWithoutRoom(light))
					continue;
				float3 lightVector = light.positionWS[eyeIndex].xyz - input.WorldPosition.xyz;
				float distSq = dot(lightVector, lightVector);
				if (!(light.lightFlags & LightLimitFix::LightFlags::Lightning) && distSq >= light.radius * light.radius)
					continue;
				float lightDist = sqrt(distSq);
				float attenuation = LightLimitFix::GetAttenuation(lightDist, light, lightVector);
				if (attenuation < 1e-5)
					continue;
				const bool isPointLightLinear = light.lightFlags & LightLimitFix::LightFlags::Linear;
				float3 lightColor = Color::PointLight(light.color.xyz, isPointLightLinear, light.lightFlags) * attenuation * light.fade * lampVisibility;
				float lightShadow = 1.0;
#					if !defined(NATIVE_LLF)
				if (light.lightFlags & LightLimitFix::LightFlags::Shadow) {
					float2 rotation;
					sincos(Math::TAU * screenNoise, rotation.y, rotation.x);
					float2x2 rotationMatrix = float2x2(rotation.x, rotation.y, -rotation.y, rotation.x);
					float3 worldPositionWS = input.WorldPosition.xyz + FrameBuffer::CameraPosAdjust[eyeIndex].xyz;
					bool shadowCoverage = false;
					lightShadow = LightLimitFix::GetShadowLightShadow(light.shadowMapIndex, worldPositionWS, rotationMatrix, pbrDetail ? 8u : 1u, sqrt(light.sizeBias), shadowCoverage);
				}
#					endif
#					if defined(SCREEN_SPACE_SHADOWS)
				if (light.lightFlags & LightLimitFix::LightFlags::ContactShadow)
					lightShadow *= localContactVisibility;
#					endif
				float3 lightDirection = lightVector / max(lightDist, EPSILON_DIVISION);
				lightShadow = ColorManagement::SceneColor::ScaleByLinear(lightShadow, canopyVisibility * (sphereNormal ? 1.0 : GrassLighting::GetClumpLightVisibility(clumpNormal, lightDirection)));

				DirectContext pointContext = CreateGrassDirectContext(normal, vertexNormal, viewDirection,
					lightDirection, lightColor, lightShadow, lightShadow);
				DirectLightingOutput pointOutput;
				[branch] if (SharedData::grassLightingSettings.EnableNewLightingModel)
					PBR::GetDirectLightInputThinSurface(pointOutput, pointContext, material, grassSurface, pbrDetail, wrap);
				else GrassLighting::GetLegacyPBRDirectLighting(pointOutput, pointContext, material, pbrDetail);
#					if defined(WETNESS_EFFECTS)
				if (pbrDetail)
					pointOutput.transmission *= WetnessEffects::ApplySurfaceWetnessDirectLighting(wetnessState, viewDirection, lightDirection, lightColor, lightShadow, pointOutput.diffuse, pointOutput.specular, wetnessDirectSpecularColor);
#					endif

				totalLighting.diffuse += pointOutput.diffuse;
				totalLighting.specular += pointOutput.specular;
				totalLighting.transmission += pointOutput.transmission;
			}
		}
	}
#				endif

	IndirectLobeWeights indirectLobes;
	IndirectContext indirectContext = CreateIndirectLightingContext(normal, vertexNormal, viewDirection);
	[branch] if (SharedData::grassLightingSettings.EnableNewLightingModel)
		PBR::GetIndirectLobeWeightsThinSurface(indirectLobes, indirectContext, material, grassSurface);
	else GrassLighting::GetLegacyPBRIndirectLighting(indirectLobes, indirectContext, material, pbrDetail);
	indirectLobes.diffuse = ColorManagement::SceneColor::ScaleByLinear(indirectLobes.diffuse, canopyVisibility);
	indirectLobes.specular = ColorManagement::SceneColor::ScaleByLinear(indirectLobes.specular, canopyVisibility);
	indirectLobes.frontTransmission = ColorManagement::SceneColor::ScaleByLinear(indirectLobes.frontTransmission, canopyVisibility);
	indirectLobes.backTransmission = ColorManagement::SceneColor::ScaleByLinear(indirectLobes.backTransmission, canopyVisibility);

	float3 wetnessReflectance = 0;
#				if defined(WETNESS_EFFECTS)
	if (pbrDetail)
		wetnessReflectance = WetnessEffects::ApplySurfaceWetnessIndirectLobeWeights(indirectLobes.diffuse, indirectLobes.specular, wetnessState, viewDirection);
	indirectLobes.frontTransmission *= 1.0 - wetnessReflectance;
	indirectLobes.backTransmission *= 1.0 - wetnessReflectance;
#				endif

	float3 directColor = totalLighting.diffuse + totalLighting.transmission;
	float3 directionalAmbientColor = Color::Ambient(max(0, SharedData::GetAmbient(normal)));
#				if defined(IBL)
	if (SharedData::iblSettings.EnableIBL)
		directionalAmbientColor = ImageBasedLighting::GetDiffuseIBL(directionalAmbientColor, -normal, input.WorldPosition.xyz);
#				endif
	directColor += indirectLobes.diffuse * directionalAmbientColor;
	float3 outputAlbedo = indirectLobes.diffuse;
	directionalAmbientColor *= outputAlbedo;
#				if defined(SKYLIGHTING)
	float skylightingDiffuse = Skylighting::GetSkylightingDiffuse(skylightingSH, positionMSSkylight, normal, vertexAO, skylightingFade);
	[branch] if ((PBRFlags & PBR::Flags::Subsurface) != 0)
		skylightingDiffuse = PBR::GetFoliageSkyVisibility(skylightingDiffuse, material.Thickness);
	Skylighting::ApplySkylighting(directColor, directionalAmbientColor, outputAlbedo, skylightingDiffuse);
#				endif

	[unroll] for (uint side = 0; side < 2; ++side)
	{
		float3 transmissionWeight = side == 0 ? indirectLobes.frontTransmission : indirectLobes.backTransmission;
		[branch] if (any(transmissionWeight > 0.0f))
		{
			float3 transmissionNormal = side == 0 ? normal : -normal;
			float3 ambientColor = Color::Ambient(max(0, SharedData::GetAmbient(transmissionNormal)));
			float3 transmittedAmbientColor = GetThinSurfaceTransmissionLighting(ambientColor, transmissionWeight, transmissionNormal,
				input.WorldPosition.xyz + FrameBuffer::CameraPosAdjust[eyeIndex].xyz - FrameBuffer::CameraPosAdjust[0].xyz, vertexAO, SharedData::grassLightingSettings.EnableNewLightingModel ? material.Thickness : 1.0f
#				if defined(SKYLIGHTING)
				,
				skylightingSH,
				skylightingFade
#				endif
			);
			if (side == 1)
				transmittedAmbientColor = PBR::GetThinSurfaceBackAmbient(directionalAmbientColor, transmittedAmbientColor);
			directColor += transmittedAmbientColor;
			directionalAmbientColor += transmittedAmbientColor;
		}
	}
	// Deferred diffuse and GI use reflection albedo without transmission.

	[branch] if (SharedData::grassLightingSettings.EnableNewLightingModel && (PBRFlags & PBR::Flags::HasEmissive) != 0)
	{
		float3 glowColor = Color::Glowmap(TexEmissiveSampler.SampleBias(SampEmissiveSampler, uv, SharedData::MipBias).xyz);
		float3 emitVertexColor = PBR::ApplyVertexAOStrength(Color::CompensateConvertedColor(Color::SrgbToLinear(input.Color.xyz)), SharedData::truePBRSettings.VertexAOStrength);
		emitVertexColor = ENABLE_LL ? Color::GamutTransform(emitVertexColor) : Color::LinearToPBRMaterial(emitVertexColor);
		glowColor = Color::AdjustUtilityColor(glowColor, SharedData::csUtilitySettings.emitColor) * SharedData::csUtilitySettings.emitColorMult * PBRParams1.z;
		directColor += glowColor * emitVertexColor;
	}

	directColor *= Color::PBRLightingScale;
	directionalAmbientColor *= Color::PBRLightingScale;
	outputAlbedo *= Color::PBRLightingScale;
	totalLighting.specular *= Color::PBRLightingScale;

	float3 outputColor = directColor;
#				if defined(LIGHT_LIMIT_FIX) && defined(LLFDEBUG)
	if (SharedData::lightLimitFixSettings.EnableLightsVisualisation) {
		if (SharedData::lightLimitFixSettings.LightsVisualisationMode < 2) {
			outputColor = Color::TurboColormap(0);
		} else {
			outputColor = Color::TurboColormap((float)lightCount / MAX_CLUSTER_LIGHTS);
		}
	}
#				endif

	// Deferred diffuse and GI must keep the same hemisphere as forward diffuse.
	float3 outputNormal = normal;
	float outputRoughness = material.Roughness;
#				if defined(WETNESS_EFFECTS)
	if (pbrDetail)
		WetnessEffects::ApplySurfaceWetnessOutput(wetnessState, outputNormal, outputRoughness);
#				endif
	float3 normalVS = normalize(FrameBuffer::WorldToView(outputNormal, false, eyeIndex));
	psout.Diffuse = float4(outputColor, 1);
	psout.NormalGlossiness = float4(GBuffer::EncodeNormal(normalVS), 1 - outputRoughness, 1);
	psout.Albedo = float4(outputAlbedo, 1);
	psout.Specular = float4(totalLighting.specular + wetnessDirectSpecularColor * Color::PBRLightingScale, 1);
	psout.Reflectance = float4(indirectLobes.specular + wetnessReflectance, 1);
	psout.Masks = float4(0, 0, Color::RGBToYCoCg(directionalAmbientColor).x, 0);
#				if defined(SCREEN_SPACE_PHYSICAL_PARTICLES)
	if (VegetationMotion::InMarkerRange(input.WorldPosition))
		psout.Masks.y = VegetationMotion::Marker;
#				endif
	psout.Masks2 = float4(1.0 - vertexAO, NeuralRenderingCategory::Encode(NeuralRenderingCategory::Foliage), 0, 1);
	if (ENABLE_LL && (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::GammaRenderTarget))
		psout.Diffuse.xyz = Color::SceneLinearToGamma(psout.Diffuse.xyz);
#				if !defined(RENDER_DEPTH)
	psout.Diffuse.rgb = PreExposure::EncodeScene(psout.Diffuse.rgb);
#					if defined(GRASS_LIGHTING)
	psout.Specular.rgb = PreExposure::EncodeScene(psout.Specular.rgb);
#					endif
#				endif
	return psout;
#			endif
}
#		else
PS_OUTPUT main(PS_INPUT input, bool frontFace : SV_IsFrontFace)
{
	PS_OUTPUT psout = (PS_OUTPUT)0;

#			if defined(SKYLIGHTING_SHADOW_VIS)
	float skylightingShadowVisibility = 1.0;
#			endif

	// Physical grass always uses the full texture for both alpha coverage and colour.
	const bool pbr = (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::GrassPBR) != 0;
#			ifdef GRASS_OPTIMIZATIONS
#				if defined(RENDER_DEPTH)
	const float isComplexMeta = input.IsComplex;
#				else
	const float isComplexMeta = input.GrassMeta.z;
#				endif
	bool complex = !pbr && isComplexMeta > 0.5;
	[branch] if (!pbr && isComplexMeta < 0.0)
#			else
	bool complex = false;
	[branch] if (!pbr)
#			endif
	{
		float x, y;
		TexBaseSampler.GetDimensions(x, y);
		const float3 complexTest = TexBaseSampler.Load(int3(0, (int)y - 1, 0)).xyz * 2.0 - 1.0;
		// Reject diffuse texels that resemble unit normals but point below the surface.
		complex = complexTest.z > 0.0 && abs(length(complexTest) - 1.0) < SharedData::grassLightingSettings.ComplexGrassThreshold;
	}

	const float2 diffuseUV = float2(input.TexCoord.x, input.TexCoord.y * (complex ? 0.5 : 1.0));
#			if defined(RENDER_DEPTH)
	const float baseAlpha = TexBaseSampler.SampleBias(SampBaseSampler, diffuseUV, SharedData::MipBias).w;
	const float diffuseAlpha = input.Fade * baseAlpha;
	if ((diffuseAlpha - AlphaTestRefRS) < 0)
		discard;

#				ifdef GRASS_OPTIMIZATIONS
	// SV_POSITION.z already contains rasterized depth.
	psout.PS.xyz = input.HPosition.zzz;
#				else
	psout.PS.xyz = input.Depth.xxx / input.Depth.yyy;
#				endif
	psout.PS.w = diffuseAlpha;
#			else
	float4 baseColor = TexBaseSampler.SampleBias(SampBaseSampler, diffuseUV, SharedData::MipBias);
#				if defined(DO_ALPHA_TEST)
	float diffuseAlpha = input.Color.w * baseColor.w;
	if ((diffuseAlpha - AlphaTestRefRS) < 0) {
		discard;
	}
#				endif

#				if defined(RAYTRACED_ILLUMINATION)
	baseColor.xyz = pbr ? Color::LinearToPBRMaterial(Color::Albedo(Color::DiffuseToWorking(baseColor.xyz, true))) : Color::Diffuse(baseColor.xyz);
#				else
	baseColor.xyz = Color::Diffuse(baseColor.xyz);
#				endif

	if (SharedData::lodBlendingSettings.DisableTerrainVertexColors)
		input.Color.xyz = 1;

	const bool fullShading = IsFullShading(input);
	// Distant shading still needs the atlas's diffuse half.
	const bool complexDetail = complex && fullShading;
	float4 specColor = complexDetail ? TexBaseSampler.SampleBias(SampBaseSampler, float2(input.TexCoord.x, 0.5 + input.TexCoord.y * 0.5), SharedData::MipBias) : 1;

	uint eyeIndex = Stereo::GetEyeIndexPS(input.HPosition, VPOSOffset);
	psout.MotionVectors = float4(MotionBlur::GetSSMotionVector(float4(input.WorldPosition, 1), float4(input.PreviousWorldPosition, 1), eyeIndex), 0, 1);

	float3 viewDirection = -normalize(input.WorldPosition.xyz);
	float3 vertexNormal = normalize(input.VertexNormal.xyz);

	float3 viewPosition = mul(FrameBuffer::CameraView[eyeIndex], float4(input.WorldPosition.xyz, 1)).xyz;
	float2 screenUV = FrameBuffer::ViewToUV(viewPosition, true, eyeIndex);
	float screenNoise = Random::InterleavedGradientNoise(Stereo::EyeStableNoiseCoord(input.HPosition.xy, SharedData::BufferDim.xy), SharedData::FrameCount);

	float3 clumpNormal = normalize(input.ClumpNormal.xyz);
	float3 faceNormal = PBR::GetThinSurfaceFaceNormal(input.WorldPosition.xyz, viewDirection, vertexNormal);
	const bool sphereNormal = (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::GrassSphereNormal) != 0;
	const bool useClumpOcclusion = !sphereNormal && !complex;
	// Winding keeps sidedness constant across interpolated blade normals.
	if (!sphereNormal && !frontFace)
		vertexNormal = -vertexNormal;

	float3 normal = vertexNormal;
	float3x3 tbn = 0;

	if (complexDetail) {
		float3 normalColor = GrassLighting::TransformNormal(specColor.xyz);
		// Reconstruct the tangent basis from derivatives because no tangents are supplied.
		tbn = GrassLighting::CalculateTBN(normal, -input.WorldPosition.xyz, input.TexCoord.xy);
		normal = normalize(mul(normalColor, tbn));
	}

	// Blend clump shading after constructing the normal-map basis.
	if (!sphereNormal) {
		normal = GrassLighting::GetClumpBlendedNormal(normal, clumpNormal);
	}
	float3 specularNormal = normal;
	if (SharedData::grassLightingSettings.EnableNewLightingModel && !sphereNormal)
		specularNormal = PBR::GetThinSurfaceNormal(normal, viewDirection);

	if (!complex || SharedData::grassLightingSettings.OverrideComplexGrassSettings)
		baseColor.xyz *= SharedData::grassLightingSettings.BasicGrassBrightness;

	float wetAmount = GrassLighting::GetRainWetness();

#				if defined(VANILLA_FRESNEL)
	const bool enableVanillaFresnel = SharedData::vanillaFresnelSettings.Enable;
	float3 F0 = enableVanillaFresnel ? max(SharedData::vanillaFresnelSettings.MinF0, saturate(specColor.w * SharedData::grassLightingSettings.SpecularStrength * SharedData::vanillaFresnelSettings.BaseF0Multiplier / Math::PI)) : 0.0;
#				else
	float3 F0 = 0.0;
#				endif
	float roughness = saturate(1.0 - SharedData::grassLightingSettings.Glossiness * 0.01);
	roughness = lerp(roughness, saturate(SharedData::wetnessEffectsSettings.GrassWetnessRoughness), wetAmount);

#				ifdef GRASS_OPTIMIZATIONS
	baseColor.xyz *= input.GrassMeta.y;
#				endif

	float vertexAO = max(max(input.Color.r, input.Color.g), input.Color.b);
#				if defined(RAYTRACED_ILLUMINATION)
	float3 vertexColor = Color::AuthoredColor(pbr ? input.Color.xyz / max(vertexAO, EPSILON_DIVISION) : input.Color.xyz);
#				else
	float3 vertexColor = Color::AuthoredColor(input.Color.xyz);
#				endif

	const bool hasSubsurface = SharedData::grassLightingSettings.EnableNewLightingModel && SharedData::grassLightingSettings.SubsurfaceScatteringAmount > 0.0;
	const float grassOpacity = 1.0 - 0.5 * saturate(SharedData::grassLightingSettings.SubsurfaceScatteringAmount);

#				if defined(WATER_EFFECTS) || defined(WETNESS_EFFECTS)
	float4 waterData = SharedData::GetWaterData(input.WorldPosition.xyz, eyeIndex);
#				endif

#				if defined(SKYLIGHTING)
#					if defined(VR)
	float3 positionMSSkylight = input.WorldPosition.xyz + FrameBuffer::CameraPosAdjust[eyeIndex].xyz - FrameBuffer::CameraPosAdjust[0].xyz;
#					else
	float3 positionMSSkylight = input.WorldPosition.xyz;
#					endif
	float skylightingFade = Skylighting::GetFadeOutFactor(positionMSSkylight);
	sh2 skylightingSH = input.SkylightingSH;
#					if defined(SKYLIGHTING_SHADOW_VIS)
	skylightingShadowVisibility = input.DirLightAndSkyVis.w;
#					endif
	float skylightingDiffuse = Skylighting::GetSkylightingDiffuse(skylightingSH, positionMSSkylight, normal, vertexAO, skylightingFade);
	if (complex && hasSubsurface)
		skylightingDiffuse = PBR::GetFoliageSkyVisibility(skylightingDiffuse, grassOpacity);
#				endif  // SKYLIGHTING

#				if defined(WETNESS_EFFECTS)
	float nearFactor = smoothstep(4096.0 * 2.5, 0.0, viewPosition.z);
	float waterHeight = waterData.w;
	float3 wetnessWorldPosition = input.WorldPosition.xyz + FrameBuffer::CameraPosAdjust[eyeIndex].xyz;
#					if defined(SKYLIGHTING)
	float wetnessOcclusion = saturate(SphericalHarmonics::Unproject(skylightingSH, float3(0, 0, 1)));
#					else
	float wetnessOcclusion = 1.0;
#					endif
	WetnessEffects::SurfaceWetnessState wetnessState = WetnessEffects::GetSurfaceWetnessState(input.WorldPosition.xyz, wetnessWorldPosition, wetnessWorldPosition, normal, vertexNormal, waterHeight, wetnessOcclusion, nearFactor, GetGrassRainWetness(vertexNormal), 0.0, false, false, eyeIndex);
	float wetnessPorosity = 1.0;
	WetnessEffects::ApplySurfaceWetnessAlbedo(baseColor.xyz, wetnessState, wetnessPorosity);
#				endif

	float3 dirLightColor = input.DirLightAndSkyVis.xyz * ShadowSampling::GetDistantShadow(input.WorldPosition.xyz + FrameBuffer::CameraPosAdjust[eyeIndex].xyz, eyeIndex);

	float dirNdotL = dot(normal, SharedData::DirLightDirection.xyz);
	const float2 lightDisk = fullShading ? LightDisk::DirectionalSource() : float2(0.0, 1.0);

	float4 shadowColor = TexShadowMaskSampler.Load(int3(input.HPosition.xy, 0));

#				if defined(WATER_EFFECTS)
	dirLightColor *= WaterEffects::ComputeCaustics(waterData, input.WorldPosition.xyz, eyeIndex);
#				endif

	float dirDetailedShadow = 1.0;
	float grassDirectionalShadowScale = 1.0;
	float nativeContactWeight = 1.0;

	// HasDirectionalShadows() admits Interior Sun cells; mirrors the
	// same swap in Lighting.hlsl / Particle.hlsl.
	if (ShadowSampling::HasDirectionalShadows()) {
		float3 worldPositionWS = input.WorldPosition.xyz + FrameBuffer::CameraPosAdjust[eyeIndex].xyz;
		float directionalCoverage;
		dirDetailedShadow *= DirectionalShadow::GetSceneDirectionalShadow(input.WorldPosition.xyz, worldPositionWS, eyeIndex, screenNoise, shadowColor.x, directionalCoverage, nativeContactWeight);
		dirLightColor *= DirectLighting::SunTint(worldPositionWS);
#				if defined(LIGHT_LIMIT_FIX)
		grassDirectionalShadowScale = Foliage::GetDirectionalShadowScale(dirDetailedShadow, directionalCoverage);
#				endif
	}
	float dirShadow = dirDetailedShadow;
	float dirFrontContactShadow = 1.0;
	float2 dirTransmissionShadow = SharedData::grassLightingSettings.EnableNewLightingModel ? dirShadow : 1.0;
	float legacyTransmissionShadowMask = dirShadow;

#				if defined(SCREEN_SPACE_SHADOWS)
	if (ShadowSampling::HasDirectionalShadows() && fullShading) {
		[branch] if (SharedData::grassLightingSettings.EnableNewLightingModel)
			dirFrontContactShadow = lerp(1.0, ScreenSpaceShadows::GetThinSurfaceScreenSpaceShadow(input.HPosition.xyz, screenUV, screenNoise, dot(faceNormal, SharedData::DirLightDirection.xyz)), nativeContactWeight);
		else
		{
			float2 screenSpaceShadows = lerp(1.0, ScreenSpaceShadows::GetScreenSpaceShadows(input.HPosition.xyz, screenUV, screenNoise), nativeContactWeight);
			if (dirNdotL >= 0.0)
				dirDetailedShadow *= screenSpaceShadows.x;
			dirTransmissionShadow *= dirNdotL >= 0.0 ? screenSpaceShadows.x : screenSpaceShadows.y;
		}
	}
#				endif  // SCREEN_SPACE_SHADOWS

	float3 diffuseColor = 0;
	float3 specularColor = 0;

	float3 lightsDiffuseColor = 0;
	float3 lightsSpecularColor = 0;
#				if defined(WETNESS_EFFECTS)
	float3 wetnessDirectSpecularColor = 0;
#				endif

	float wrapAmount = saturate(input.ClumpNormal.w * 10.0) * 0.5 * (!complex);

#				if defined(SKYLIGHTING) && defined(SKYLIGHTING_SHADOW_VIS)
	if (SharedData::grassLightingSettings.EnableNewLightingModel)
		dirTransmissionShadow = SharedData::InInterior ? 1.0 : skylightingShadowVisibility;
#				endif

#				if defined(SKYLIGHTING_SHADOW_VIS)
	if (!SharedData::InInterior)
		legacyTransmissionShadowMask = skylightingShadowVisibility;
#				endif

	// Receiver opacity cannot determine whether the object blocking sunlight transmits it.
	const float2 materialTransmissionShadow = min(dirTransmissionShadow, dirShadow);

	float canopyVisibility = GrassLighting::GetCanopyVisibility(input.VertexNormal.w);
	float dirClumpVisibility = canopyVisibility * (useClumpOcclusion ? GrassLighting::GetClumpLightVisibility(clumpNormal, SharedData::DirLightDirection.xyz) : 1.0);
	dirDetailedShadow = ColorManagement::SceneColor::ScaleByLinear(dirDetailedShadow * dirFrontContactShadow, dirClumpVisibility);
	dirTransmissionShadow.x = ColorManagement::SceneColor::ScaleByLinear(dirTransmissionShadow.x * dirFrontContactShadow, dirClumpVisibility);
	dirTransmissionShadow.y = ColorManagement::SceneColor::ScaleByLinear(dirTransmissionShadow.y, dirClumpVisibility);
	const float dirClumpScale = ColorManagement::SceneColor::ScaleByLinear(1.0, dirClumpVisibility);

	float3 albedo = baseColor.xyz * vertexColor;
#				if defined(SNOW_COVER)
	if (SnowCover::IsActive()) {
#					if defined(SKYLIGHTING)
		float snowSkyVisibility = skylightingDiffuse;
#					else
		float snowSkyVisibility = 1.0;
#					endif
		SnowCover::ApplyGrassSnow(albedo, normal, input.WorldPosition.xyz, input.TexCoord.xy, viewPosition.xyz, snowSkyVisibility, complex, eyeIndex, TexBaseSampler);
	}
#				endif
	if (!SharedData::grassLightingSettings.EnableNewLightingModel)
		specularNormal = normal;

	float3 reflectionAlbedo, frontTransmissionAlbedo, backTransmissionAlbedo;
	GrassLighting::GetSubsurfaceAlbedos(albedo, SharedData::grassLightingSettings.SubsurfaceScatteringAmount,
		SharedData::grassLightingSettings.SubsurfaceBalance, reflectionAlbedo, frontTransmissionAlbedo, backTransmissionAlbedo);
	// Basic grass uses its split albedo as the full scattering budget.
	float3 shineThroughAlbedo = complex && hasSubsurface ? albedo : 0.0;
	float3 transmissionRadiance;
	GrassLighting::GetDirectLighting(albedo, reflectionAlbedo, frontTransmissionAlbedo, backTransmissionAlbedo, shineThroughAlbedo, grassOpacity, dirLightColor * Color::VanillaNormalization(),
		dirNdotL, dot(viewDirection, SharedData::DirLightDirection.xyz), SharedData::grassLightingSettings.EnableWrappedLighting ? wrapAmount : 0.0, dirDetailedShadow, materialTransmissionShadow * dirClumpScale, lightsDiffuseColor, transmissionRadiance, lightDisk);
	[branch] if (SharedData::foliageLightingSettings.EnableGrassScattering != 0)
	{
		float foliageShadow = min(dirTransmissionShadow.x, dirTransmissionShadow.y) * (SharedData::grassLightingSettings.EnableNewLightingModel ? 1.0 : legacyTransmissionShadowMask);
		foliageShadow = min(foliageShadow, dirShadow * dirClumpScale);
		lightsDiffuseColor += albedo * dirLightColor * foliageShadow * grassDirectionalShadowScale * GetFoliageTransmission(dirNdotL, dot(viewDirection, SharedData::DirLightDirection.xyz), lightDisk) * Color::VanillaNormalization();
	}

	float3 dirDiffuseColor = lightsDiffuseColor;
	float3 dirSpecularColor = 0;
	if (complexDetail)
		dirSpecularColor = dirDetailedShadow * GrassLighting::GetLightSpecularInput(SharedData::DirLightDirection.xyz, viewDirection, specularNormal, dirLightColor, roughness, F0, lightDisk) * Color::VanillaNormalization();
#				if defined(WETNESS_EFFECTS)
	if (fullShading)
		transmissionRadiance *= WetnessEffects::ApplySurfaceWetnessDirectLighting(wetnessState, viewDirection, SharedData::DirLightDirection.xyz, dirLightColor, dirDetailedShadow * Color::PBRLightingCompensation * Color::PBRLightingScale, dirDiffuseColor, dirSpecularColor, wetnessDirectSpecularColor, lightDisk);
#				endif
	lightsDiffuseColor = dirDiffuseColor;
	lightsSpecularColor += dirSpecularColor;

#				if defined(LIGHT_LIMIT_FIX)
	uint clusterIndex = 0;
	uint lightCount = 0;

	if (LightLimitFix::GetClusterIndex(screenUV, viewPosition.z, input.WorldPosition.xyz, eyeIndex, clusterIndex)) {
#					if defined(NATIVE_LLF)
		const LightLimitFix::LightGrid clusterGrid = LightLimitFix::GetLightGrid(clusterIndex);
		lightCount = clusterGrid.lightCount;
#					else
		lightCount = LightLimitFix::lightGrid[clusterIndex].lightCount;
#					endif
		if (lightCount) {
#					if defined(NATIVE_LLF)
			uint lightOffset = clusterGrid.offset;
#					else
			uint lightOffset = LightLimitFix::lightGrid[clusterIndex].offset;
#					endif

			const float3 lampVisibility = DirectLighting::LampVisibility(input.WorldPosition.xyz + FrameBuffer::CameraPosAdjust[eyeIndex].xyz);
			const uint lampCount = GrassLampCount(lightCount, lampVisibility);
			[loop] for (uint i = 0; i < lampCount; i++)
			{
				uint clusteredLightIndex = LightLimitFix::GetLightIndex(lightOffset + i);
				LightLimitFix::Light light = LightLimitFix::LoadClusterLight(clusteredLightIndex, eyeIndex);
				if (LightLimitFix::IsLightIgnoredWithoutRoom(light))
					continue;

				float3 lightDirection = light.positionWS[eyeIndex].xyz - input.WorldPosition.xyz;
				float distSq = dot(lightDirection, lightDirection);
				if (!(light.lightFlags & LightLimitFix::LightFlags::Lightning) && distSq >= light.radius * light.radius)
					continue;
				float lightDist = sqrt(distSq);

				float intensityMultiplier = LightLimitFix::GetAttenuation(lightDist, light, lightDirection);
				if (intensityMultiplier < 1e-5)
					continue;

				const bool isPointLightLinear = light.lightFlags & LightLimitFix::LightFlags::Linear;
				float3 lightColor = Color::PointLight(light.color.xyz, isPointLightLinear, light.lightFlags) * intensityMultiplier * light.fade * lampVisibility;
				float lightShadow = 1.0;

#					if !defined(NATIVE_LLF)
				float shadowComponent = 1.0;
				bool shadowCoverage = false;
				if (light.lightFlags & LightLimitFix::LightFlags::Shadow) {
					// Per-pixel PCF rotation + world-space position for new SLF shadow API.
					// Replaces the old shadowColor[light.shadowLightIndex] vanilla path which
					// referenced a now-renamed Light field (shadowLightIndex -> shadowMapIndex)
					// and bypassed the SLF shadow infrastructure.
					float2 rotation;
					sincos(Math::TAU * screenNoise, rotation.y, rotation.x);
					float2x2 rotationMatrix = float2x2(rotation.x, rotation.y, -rotation.y, rotation.x);
					float3 worldPositionWS = input.WorldPosition.xyz + FrameBuffer::CameraPosAdjust[eyeIndex].xyz;
					shadowComponent = LightLimitFix::GetShadowLightShadow(light.shadowMapIndex, worldPositionWS, rotationMatrix, fullShading ? 8u : 1u, sqrt(light.sizeBias), shadowCoverage);
					lightShadow *= shadowComponent;
				}
#					endif

				float3 normalizedLightDirection = lightDirection / max(lightDist, EPSILON_DIVISION);

				float3 pointLightColor = lightColor;
				lightShadow = ColorManagement::SceneColor::ScaleByLinear(lightShadow, canopyVisibility * (useClumpOcclusion ? GrassLighting::GetClumpLightVisibility(clumpNormal, normalizedLightDirection) : 1.0));
				lightColor *= lightShadow;

				float NdotL = dot(normal, normalizedLightDirection);
				float3 lightDiffuseColor, lightTransmissionColor;
				GrassLighting::GetDirectLighting(albedo, reflectionAlbedo, frontTransmissionAlbedo, backTransmissionAlbedo, shineThroughAlbedo, grassOpacity, lightColor * Color::VanillaNormalization(),
					NdotL, dot(viewDirection, normalizedLightDirection), SharedData::grassLightingSettings.EnableWrappedLighting ? wrapAmount : 0.0, 1.0, 1.0, lightDiffuseColor, lightTransmissionColor);
				[branch] if (SharedData::foliageLightingSettings.EnableGrassScattering != 0)
					lightDiffuseColor += albedo * lightColor * GetFoliageTransmission(NdotL, dot(viewDirection, normalizedLightDirection)) * Color::VanillaNormalization();
				float3 lightSpecularColor = 0;

				if (complexDetail)
					lightSpecularColor = GrassLighting::GetLightSpecularInput(normalizedLightDirection, viewDirection, specularNormal, lightColor, roughness, F0) * Color::VanillaNormalization();
#					if defined(WETNESS_EFFECTS)
				if (fullShading)
					lightTransmissionColor *= WetnessEffects::ApplySurfaceWetnessDirectLighting(wetnessState, viewDirection, normalizedLightDirection, pointLightColor, lightShadow * Color::PBRLightingCompensation * Color::PBRLightingScale, lightDiffuseColor, lightSpecularColor, wetnessDirectSpecularColor);
#					endif
				transmissionRadiance += lightTransmissionColor;
				lightsDiffuseColor += lightDiffuseColor;
				lightsSpecularColor += lightSpecularColor;
			}
		}
	}
#				endif  // LIGHT_LIMIT_FIX

	diffuseColor += lightsDiffuseColor;

	float3 directionalAmbientColor = Color::Ambient(max(0, SharedData::GetAmbient(normal)));

#				if defined(IBL)
	if (SharedData::iblSettings.EnableIBL) {
#					if defined(SKYLIGHTING) && !defined(INTERIOR)
		directionalAmbientColor = ImageBasedLighting::GetDiffuseIBLOccluded(directionalAmbientColor, -normal, skylightingDiffuse, input.WorldPosition.xyz);
#					else
		directionalAmbientColor = ImageBasedLighting::GetDiffuseIBL(directionalAmbientColor, -normal, input.WorldPosition.xyz);
#					endif
	}
#				endif

	float3 reflectance = 0;
	float3 diffuseLobeWeight = reflectionAlbedo;
#				if defined(WETNESS_EFFECTS)
	float3 wetnessReflectance = 0;
	if (fullShading)
		wetnessReflectance = WetnessEffects::ApplySurfaceWetnessIndirectLobeWeights(diffuseLobeWeight, reflectance, wetnessState, viewDirection);
	frontTransmissionAlbedo *= 1.0 - wetnessReflectance;
	backTransmissionAlbedo *= 1.0 - wetnessReflectance;
#				endif

	directionalAmbientColor = ColorManagement::SceneColor::ScaleByLinear(directionalAmbientColor * diffuseLobeWeight, canopyVisibility);
	diffuseColor += directionalAmbientColor;

#				if defined(SKYLIGHTING)
#					if defined(IBL) && !defined(INTERIOR)
	if (!SharedData::iblSettings.EnableIBL)
#					endif
	{
		Skylighting::ApplySkylighting(diffuseColor, directionalAmbientColor, diffuseLobeWeight, skylightingDiffuse);
	}
#				endif

	[unroll] for (uint side = 0; side < 2; ++side)
	{
		float3 transmissionAlbedo = ColorManagement::SceneColor::ScaleByLinear(side == 0 ? frontTransmissionAlbedo : backTransmissionAlbedo, canopyVisibility);
		[branch] if (any(transmissionAlbedo > 0.0))
		{
			float3 transmissionNormal = side == 0 ? normal : -normal;
			float3 ambientColor = Color::Ambient(max(0, SharedData::GetAmbient(transmissionNormal)));
			float3 transmittedAmbientColor = GetThinSurfaceTransmissionLighting(ambientColor, transmissionAlbedo, transmissionNormal,
				input.WorldPosition.xyz + FrameBuffer::CameraPosAdjust[eyeIndex].xyz - FrameBuffer::CameraPosAdjust[0].xyz, vertexAO, complex ? grassOpacity : 1.0
#				if defined(SKYLIGHTING)
				,
				skylightingSH,
				skylightingFade
#				endif
			);
			if (side == 1)
				transmittedAmbientColor = PBR::GetThinSurfaceBackAmbient(directionalAmbientColor, transmittedAmbientColor);
			diffuseColor += transmittedAmbientColor;
			directionalAmbientColor += transmittedAmbientColor;
		}
	}

	diffuseColor += transmissionRadiance;

	specularColor += lightsSpecularColor;
#				if defined(VANILLA_FRESNEL)
	if (!(SharedData::vanillaFresnelSettings.Enable && SharedData::vanillaFresnelSettings.EnableGGXOnGrass))
#				endif
		specularColor *= specColor.w * SharedData::grassLightingSettings.SpecularStrength;
#				if defined(WETNESS_EFFECTS)
	specularColor += wetnessDirectSpecularColor;
#				endif

#				if defined(LIGHT_LIMIT_FIX) && defined(LLFDEBUG)
	if (SharedData::lightLimitFixSettings.EnableLightsVisualisation) {
		if (SharedData::lightLimitFixSettings.LightsVisualisationMode == 0) {
			diffuseColor.xyz = Color::TurboColormap(0);
		} else if (SharedData::lightLimitFixSettings.LightsVisualisationMode == 1) {
			diffuseColor.xyz = Color::TurboColormap(0);
		} else {
			diffuseColor.xyz = Color::TurboColormap((float)lightCount / MAX_CLUSTER_LIGHTS);
		}
	} else {
		psout.Diffuse = float4(diffuseColor, 1);
	}
#				else
	psout.Diffuse.xyz = diffuseColor;
#				endif

	float3 outputNormal = normal;
	float outputRoughness = roughness;
#				if defined(WETNESS_EFFECTS)
	if (fullShading)
		WetnessEffects::ApplySurfaceWetnessOutput(wetnessState, outputNormal, outputRoughness);
#				endif
	float3 normalVS = normalize(FrameBuffer::WorldToView(outputNormal, false, eyeIndex));
#				if defined(WETNESS_EFFECTS)
	psout.Reflectance = float4(reflectance + wetnessReflectance, 1);
#				else
	psout.Reflectance = float4(reflectance, 1);
#				endif
#				if defined(RAYTRACED_ILLUMINATION)
	psout.Albedo = float4(pbr ? albedo : diffuseLobeWeight, 1);
#				else
	psout.Albedo = float4(diffuseLobeWeight, 1);
#				endif
	psout.NormalGlossiness = float4(GBuffer::EncodeNormal(normalVS), 1.0 - outputRoughness, 1);

	psout.Specular = float4(specularColor, 1);
	psout.Masks = float4(0, 0, Color::RGBToYCoCg(directionalAmbientColor).x, 0);
#				if defined(SCREEN_SPACE_PHYSICAL_PARTICLES)
	if (VegetationMotion::InMarkerRange(input.WorldPosition))
		psout.Masks.y = VegetationMotion::Marker;
#				endif
#				if defined(RAYTRACED_ILLUMINATION)
	if (pbr) {
		float film = wetAmount;
#					if defined(WETNESS_EFFECTS)
		film = max(film, wetnessState.glossinessSpecular);
#					endif
		psout.Masks.y = (psout.Masks.y == VegetationMotion::Marker ? kIlluminationVegetationMask : kIlluminationDryMask) + saturate(film);
	}
#				endif
	psout.Masks2 = float4(1.0 - vertexAO, NeuralRenderingCategory::Encode(NeuralRenderingCategory::Foliage), 0, 0);
#			endif
#			if !defined(RENDER_DEPTH)
	if (ENABLE_LL && (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::GammaRenderTarget))
		psout.Diffuse.xyz = Color::SceneLinearToGamma(psout.Diffuse.xyz);
#			endif
#			if !defined(RENDER_DEPTH)
	psout.Diffuse.rgb = PreExposure::EncodeScene(psout.Diffuse.rgb);
#				if defined(GRASS_LIGHTING)
	psout.Specular.rgb = PreExposure::EncodeScene(psout.Specular.rgb);
#				endif
#			endif
	return psout;
}
#		endif  // TRUE_PBR
#	else
PS_OUTPUT main(PS_INPUT input)
{
	PS_OUTPUT psout;

#		if defined(RENDER_DEPTH)
	const float baseAlpha = TexBaseSampler.SampleBias(SampBaseSampler, input.TexCoord.xy, SharedData::MipBias).w;
	const float diffuseAlpha = input.Fade * baseAlpha;
	if ((diffuseAlpha - AlphaTestRefRS) < 0) {
		discard;
	}

#			ifdef GRASS_OPTIMIZATIONS
	psout.PS.xyz = input.HPosition.zzz;
#			else
	psout.PS.xyz = input.Depth.xxx / input.Depth.yyy;
#			endif
	psout.PS.w = diffuseAlpha;
#		else
	float4 baseColor = TexBaseSampler.SampleBias(SampBaseSampler, input.TexCoord.xy, SharedData::MipBias);
#			if defined(RAYTRACED_ILLUMINATION)
	const bool pbr = (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::GrassPBR) != 0;
	if (pbr)
		baseColor.xyz = Color::LinearToPBRMaterial(Color::Albedo(Color::DiffuseToWorking(baseColor.xyz, true)));
#			endif
#			if defined(DO_ALPHA_TEST)
	const float diffuseAlpha = input.Color.w * baseColor.w;
	if ((diffuseAlpha - AlphaTestRefRS) < 0)
		discard;
#			endif

#			ifdef GRASS_OPTIMIZATIONS
	baseColor.xyz *= input.GrassMeta.y;
#			endif

	if (SharedData::lodBlendingSettings.DisableTerrainVertexColors)
		input.Color.xyz = 1;

	uint eyeIndex = Stereo::GetEyeIndexPS(input.HPosition, VPOSOffset);

	float3 viewPosition = mul(FrameBuffer::CameraView[eyeIndex], float4(input.WorldPosition.xyz, 1)).xyz;
	float2 screenUV = FrameBuffer::ViewToUV(viewPosition, true, eyeIndex);
	float screenNoise = Random::InterleavedGradientNoise(Stereo::EyeStableNoiseCoord(input.HPosition.xy, SharedData::BufferDim.xy), SharedData::FrameCount);

	float4 shadowColor = TexShadowMaskSampler.Load(int3(input.HPosition.xy, 0));

	const bool fullShading = IsFullShading(input);
	float3 dirLightColor = input.DirLightAndSkyVis.xyz * ShadowSampling::GetDistantShadow(input.WorldPosition.xyz + FrameBuffer::CameraPosAdjust[eyeIndex].xyz, eyeIndex);
#			if defined(WATER_EFFECTS)
	dirLightColor *= WaterEffects::ComputeCaustics(SharedData::GetWaterData(input.WorldPosition.xyz, eyeIndex), input.WorldPosition.xyz, eyeIndex);
#			endif

	float dirDetailedShadow = 1.0;
	float nativeContactWeight = 1.0;

	// HasDirectionalShadows() admits Interior Sun cells; mirrors the
	// same swap in Lighting.hlsl / Particle.hlsl.
	if (ShadowSampling::HasDirectionalShadows()) {
		float3 worldPositionWS = input.WorldPosition.xyz + FrameBuffer::CameraPosAdjust[eyeIndex].xyz;
		float directionalCoverage;
		dirDetailedShadow = DirectionalShadow::GetSceneDirectionalShadow(input.WorldPosition.xyz, worldPositionWS, eyeIndex, screenNoise, shadowColor.x, directionalCoverage, nativeContactWeight);
		dirLightColor *= DirectLighting::SunTint(worldPositionWS);
	}

#			if defined(SCREEN_SPACE_SHADOWS)
	if (ShadowSampling::HasDirectionalShadows() && fullShading)
		dirDetailedShadow *= lerp(1.0, ScreenSpaceShadows::GetScreenSpaceShadow(input.HPosition.xyz, screenUV, screenNoise, eyeIndex), nativeContactWeight);
#			endif  // SCREEN_SPACE_SHADOWS

	float3 diffuseColor = dirLightColor * dirDetailedShadow * LightDisk::DiffuseCosine(input.DirLightAngle, fullShading ? LightDisk::DirectionalSource() : float2(0.0, 1.0));

#			if defined(LIGHT_LIMIT_FIX)
	uint clusterIndex = 0;
	uint lightCount = 0;

	if (LightLimitFix::GetClusterIndex(screenUV, viewPosition.z, input.WorldPosition.xyz, eyeIndex, clusterIndex)) {
#				if defined(NATIVE_LLF)
		const LightLimitFix::LightGrid clusterGrid = LightLimitFix::GetLightGrid(clusterIndex);
		lightCount = clusterGrid.lightCount;
#				else
		lightCount = LightLimitFix::lightGrid[clusterIndex].lightCount;
#				endif
		if (lightCount) {
#				if defined(NATIVE_LLF)
			uint lightOffset = clusterGrid.offset;
#				else
			uint lightOffset = LightLimitFix::lightGrid[clusterIndex].offset;
#				endif

			const float3 lampVisibility = DirectLighting::LampVisibility(input.WorldPosition.xyz + FrameBuffer::CameraPosAdjust[eyeIndex].xyz);
			const uint lampCount = GrassLampCount(lightCount, lampVisibility);
			[loop] for (uint i = 0; i < lampCount; i++)
			{
				uint clusteredLightIndex = LightLimitFix::GetLightIndex(lightOffset + i);
				LightLimitFix::Light light = LightLimitFix::LoadClusterLight(clusteredLightIndex, eyeIndex);
				if (LightLimitFix::IsLightIgnoredWithoutRoom(light))
					continue;

				float3 lightDirection = light.positionWS[eyeIndex].xyz - input.WorldPosition.xyz;
				float distSq = dot(lightDirection, lightDirection);
				if (!(light.lightFlags & LightLimitFix::LightFlags::Lightning) && distSq >= light.radius * light.radius)
					continue;
				float lightDist = sqrt(distSq);

				float intensityMultiplier = LightLimitFix::GetAttenuation(lightDist, light, lightDirection);
				if (intensityMultiplier < 1e-5)
					continue;

				const bool isPointLightLinear = light.lightFlags & LightLimitFix::LightFlags::Linear;
				float3 lightColor = Color::PointLight(light.color.xyz, isPointLightLinear, light.lightFlags) * intensityMultiplier * light.fade * lampVisibility;

				float lightShadow = 1.0;

#				if !defined(NATIVE_LLF)
				float shadowComponent = 1.0;
				bool shadowCoverage = false;
				if (light.lightFlags & LightLimitFix::LightFlags::Shadow) {
					// Per-pixel PCF rotation + world-space position for new SLF shadow API.
					// Replaces the old shadowColor[light.shadowLightIndex] vanilla path.
					float2 rotation;
					sincos(Math::TAU * screenNoise, rotation.y, rotation.x);
					float2x2 rotationMatrix = float2x2(rotation.x, rotation.y, -rotation.y, rotation.x);
					float3 worldPositionWS = input.WorldPosition.xyz + FrameBuffer::CameraPosAdjust[eyeIndex].xyz;
					shadowComponent = LightLimitFix::GetShadowLightShadow(light.shadowMapIndex, worldPositionWS, rotationMatrix, fullShading ? 8u : 1u, sqrt(light.sizeBias), shadowCoverage);
					lightShadow *= shadowComponent;
				}
#				endif

				lightColor *= lightShadow;

				diffuseColor += lightColor;
			}
		}
	}
#			endif  // LIGHT_LIMIT_FIX

#			ifdef GRASS_OPTIMIZATIONS
	float3 ddx = ddx_coarse(viewPosition);
	float3 ddy = ddy_coarse(viewPosition);
#			else
	float3 ddx = ddx_coarse(input.ViewSpacePosition);
	float3 ddy = ddy_coarse(input.ViewSpacePosition);
#			endif
	float3 normalVS = -normalize(cross(ddx, ddy));
	float3 normal = normalize(FrameBuffer::ViewToWorld(normalVS, false, eyeIndex));
	if (dot(normal, -normalize(input.WorldPosition.xyz)) < 0.0)
		normal = -normal;

	float3 vertexColor = Color::AuthoredColor(input.Color.xyz);

#			if defined(SKYLIGHTING)
#				if defined(VR)
	float3 positionMSSkylight = input.WorldPosition.xyz + FrameBuffer::CameraPosAdjust[eyeIndex].xyz - FrameBuffer::CameraPosAdjust[0].xyz;
#				else
	float3 positionMSSkylight = input.WorldPosition.xyz;
#				endif
	sh2 skylightingSH = input.SkylightingSH;
	float skylightingDiffuse = Skylighting::GetSkylightingDiffuse(skylightingSH, positionMSSkylight, normal);
#			endif  // SKYLIGHTING

	float3 directionalAmbientColor = Color::Ambient(max(0, SharedData::GetAmbient(normal)));

#			if defined(IBL)
	if (SharedData::iblSettings.EnableIBL) {
#				if defined(SKYLIGHTING) && !defined(INTERIOR)
		directionalAmbientColor = ImageBasedLighting::GetDiffuseIBLOccluded(directionalAmbientColor, -normal, skylightingDiffuse, input.WorldPosition.xyz);
#				else
		directionalAmbientColor = ImageBasedLighting::GetDiffuseIBL(directionalAmbientColor, -normal, input.WorldPosition.xyz);
#				endif
	}
#			endif

	float3 albedo = baseColor.xyz * vertexColor;

	diffuseColor = diffuseColor * Color::VanillaNormalization() + directionalAmbientColor;

	diffuseColor *= albedo;
	directionalAmbientColor *= albedo;

#			if defined(SKYLIGHTING)
#				if defined(IBL) && !defined(INTERIOR)
	if (!SharedData::iblSettings.EnableIBL)
#				endif
	{
		Skylighting::ApplySkylighting(diffuseColor, directionalAmbientColor, albedo, skylightingDiffuse);
	}
#			endif

	psout.Diffuse.xyz = FogNearColor.w * diffuseColor;

	psout.Diffuse.w = 1;

#			if !defined(DEFERRED) && defined(PHYSICAL_SKY)
	if (SharedData::physSkyData.enabled) {
		const bool inReflection = (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::InReflection) != 0;
		const float3 physSkyViewDir = normalize(input.WorldPosition.xyz);
		if (inReflection)
			psout.Diffuse.xyz = PhysSky::CompositeAerialPerspectiveReflection(psout.Diffuse.xyz, physSkyViewDir, length(input.WorldPosition.xyz), SampColorSampler);
		else
			psout.Diffuse.xyz = PhysSky::CompositeAerialPerspective(psout.Diffuse.xyz, physSkyViewDir, input.HPosition.xy, Stereo::ConvertToStereoUV(screenUV, eyeIndex), length(input.WorldPosition.xyz), SampColorSampler);
	}
#			endif

	psout.MotionVectors = float4(MotionBlur::GetSSMotionVector(float4(input.WorldPosition, 1), float4(input.PreviousWorldPosition, 1), eyeIndex), 0, 1);
	psout.Normal.xy = GBuffer::EncodeNormal(normalVS);
	psout.Normal.zw = 0;

	psout.Albedo = float4(albedo, 1);
	psout.Masks = float4(0, 0, Color::RGBToYCoCg(directionalAmbientColor).x, 0);
#			if defined(SCREEN_SPACE_PHYSICAL_PARTICLES)
	if (VegetationMotion::InMarkerRange(input.WorldPosition))
		psout.Masks.y = VegetationMotion::Marker;
#			endif
#			if defined(RAYTRACED_ILLUMINATION)
	if (pbr)
		psout.Masks.y = psout.Masks.y == VegetationMotion::Marker ? kIlluminationVegetationMask : kIlluminationDryMask;
#			endif
	psout.Masks2 = float4(0, NeuralRenderingCategory::Encode(NeuralRenderingCategory::Foliage), 0, 0);
#		endif

#		if !defined(RENDER_DEPTH)
	if (ENABLE_LL && (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::GammaRenderTarget))
		psout.Diffuse.xyz = Color::SceneLinearToGamma(psout.Diffuse.xyz);
#		endif
#		if !defined(RENDER_DEPTH)
	psout.Diffuse.rgb = PreExposure::EncodeScene(psout.Diffuse.rgb);
#			if defined(GRASS_LIGHTING)
	psout.Specular.rgb = PreExposure::EncodeScene(psout.Specular.rgb);
#			endif
#		endif
	return psout;
}
#	endif

#endif  // PSHADER
