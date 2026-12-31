// SPDX-License-Identifier: MIT AND (LicenseRef-GPL-3.0-with-Modding-Exception WITH GPL-3.0-linking-source-exception)
// Original code Copyright (c) 2022 Ilya Perapechka (MIT), modifications GPL-3.0 with Modding Exception (see EXCEPTIONS.md)
#if defined(SKINNED) || defined(SKIN) || defined(FACEGEN) || defined(FACEGEN_RGB_TINT) || defined(EYE) || defined(HAIR)
#	undef SNOW_COVER
#endif
// Snow Deformation mirrors the landscape outputs by register and coatings borrow the landscape seams texture slots;
// SKINNED cannot gate the interpolator because TruePBR clears it for pixels.
#if defined(SCREEN_SPACE_PHYSICAL_PARTICLES) && !defined(LANDSCAPE)
#	define SSPP_ACTOR_COATINGS
#endif
#define SSPP_COATING_LIGHTING_BINDINGS

#define LIGHTING
#define PHYSSKY_CACHED_DIRLIGHT_TR

#include "Common/Color.hlsli"
#include "Common/ColorManagement.hlsli"
#include "Common/FrameBuffer.hlsli"
#include "Common/GBuffer.hlsli"
#include "Common/LodLandscape.hlsli"
#include "Common/Math.hlsli"
#include "Common/MotionBlur.hlsli"
#include "Common/NeuralRenderingCategory.hlsli"
#include "Common/Permutation.hlsli"
#include "Common/Random.hlsli"
#include "Common/ReverseZ.hlsli"
#include "Common/Shading.hlsli"
#include "Common/SharedData.hlsli"
#include "Common/Skinned.hlsli"
#include "Common/Triplanar.hlsli"
#include "Common/VR.hlsli"
#include "Common/VegetationMotion.hlsli"

#if defined(RAYTRACED_ILLUMINATION) && defined(PSHADER) && defined(ENVMAP) && !defined(VR) && !defined(TRUE_PBR)
#	include "Common/IlluminationMaterialFlags.hlsli"
#	define ILLUMINATION_SHORE_MESH
#endif

#if defined(VSHADER)
#	include "Common/TreeWind.hlsli"
#endif

#if defined(FUR_SHELLS)
#	include "FurShells/FurShells.hlsli"

float GetFurWet()
{
#	if defined(WETNESS_EFFECTS) && !defined(HAIR) && !defined(EYE) && !defined(LANDSCAPE)
	return FurShells::GetWetFactor(SharedData::wetnessEffectsSettings.CharacterRetainedWetness,
		(Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::IsCharacterRainSurface) != 0);
#	else
	return 0.0;
#	endif
}
#endif

#if defined(DETAIL_MAPS)
#	include "DetailMaps/DetailMaps.hlsli"
#endif

#if defined(FACEGEN) || defined(FACEGEN_RGB_TINT)
#	define SKIN
#endif

#if !defined(DYNAMIC_CUBEMAPS) && defined(IBL)
#	undef IBL
#endif

#if defined(IBL) && !defined(DEFERRED)
#	define CAPTURE_REFLECTION_RADIANCE
#endif

#if (defined(TREE_ANIM) || defined(LANDSCAPE)) && !defined(VC)
#	define VC
#endif  // TREE_ANIM || LANDSCAPE || !VC

#if defined(LODOBJECTS) || defined(LODOBJECTSHD) || defined(LODLANDNOISE) || defined(WORLD_MAP)
#	define LOD
#endif

#if defined(SNOW_COVER)
#	if defined(TRUE_PBR) && !defined(GLINT)
#		define SNOW_COVER_GLINT
#		define GLINT
#	endif
#endif

// The terrain virtual texture bake blends the layers itself, so it never reads the virtual texture, and draws undisplaced.
#if defined(EM_VT_BAKE)
#	undef EM_TERRAIN_VT
#	undef SNOW_DEFORMATION
#endif

#if defined(VSHADER)
struct VS_INPUT
{
	float4 Position: POSITION0;
	float2 TexCoord0: TEXCOORD0;
#	if !defined(MODELSPACENORMALS)
	float4 Normal: NORMAL0;
	float4 Bitangent: BINORMAL0;
#	endif  // !MODELSPACENORMALS

#	if defined(VC)
	float4 Color: COLOR0;
#		if defined(LANDSCAPE)
	float4 LandBlendWeights1: TEXCOORD2;
	float4 LandBlendWeights2: TEXCOORD3;
#		endif  // LANDSCAPE
#	endif      // VC
#	if defined(SKINNED)
	float4 BoneWeights: BLENDWEIGHT0;
	float4 BoneIndices: BLENDINDICES0;
#	endif  // SKINNED
#	if defined(EYE)
	float EyeParameter: TEXCOORD2;
#	endif  // EYE
#	if defined(VR) || defined(FUR_SHELLS)
	uint InstanceID: SV_INSTANCEID;
#	endif  // VR || FUR_SHELLS
#	if defined(SSPP_ACTOR_COATINGS) && defined(SKINNED)
	// Keep the engine's existing input-layout registers unchanged; tree-wind shaders (never skinned) take SV_VertexID in main.
	uint VertexID: SV_VertexID;
#	endif
};
#endif

struct VS_OUTPUT
{
	float4 Position: SV_POSITION0;
#ifdef SSPP_ACTOR_COATINGS
	float3 CoatingPosition: TEXCOORD8;
#endif
#if (defined(PROJECTED_UV) && !defined(SKINNED)) || defined(LANDSCAPE)
	float4
#else
	float2
#endif  // (defined (PROJECTED_UV) && !defined(SKINNED)) || defined(LANDSCAPE)
		TexCoord0: TEXCOORD0;

#if defined(WORLD_MAP)
	float3 InputPosition: TEXCOORD4;
#endif

#if defined(SKINNED) || !defined(MODELSPACENORMALS)
	float3 TBN0: TEXCOORD1;
	float3 TBN1: TEXCOORD2;
	float3 TBN2: TEXCOORD3;
#endif  // defined(SKINNED) || !defined(MODELSPACENORMALS)
#if defined(EYE)
	float3 EyeNormal: TEXCOORD6;
#elif defined(LANDSCAPE)
	float4 LandBlendWeights1: TEXCOORD6;
	float4 LandBlendWeights2: TEXCOORD7;
#elif defined(PROJECTED_UV) && !defined(SKINNED)
	float3 TexProj: TEXCOORD7;
#endif  // EYE

	float4 WorldPosition: POSITION1;
	float4 PreviousWorldPosition: POSITION2;
	float4 Color: COLOR0;
	float4 FogParam: COLOR1;

#if defined(VR)
	float ClipDistance: SV_ClipDistance0;  // o11
	float CullDistance: SV_CullDistance0;  // p11
#endif

#if defined(LANDSCAPE) && defined(SNOW_DEFORMATION)
	float4 ModelPosition: TEXCOORD12;  // xyz: model position; w: snow blanket penetration
#else
	float3 ModelPosition: TEXCOORD12;
#endif
#if defined(FUR_SHELLS)
	nointerpolation float FurShell: TEXCOORD13;
	float4 FurRoot: TEXCOORD14;
	float3 FurTouch: TEXCOORD15;
#endif
};
#ifdef VSHADER
#	if defined(SSPP_ACTOR_COATINGS) && defined(SKINNED)
#		include "ScreenSpacePhysicalParticles/Actors/ActorGeneratedUV.hlsli"
#	endif

cbuffer PerTechnique : register(b0)
{
#	if !defined(VR)
	float4 HighDetailRange[1] : packoffset(c0);  // loaded cells center in xy, size in zw
	float4 FogParam : packoffset(c1);
	float4 FogNearColor : packoffset(c2);
	float4 FogFarColor : packoffset(c3);
#	else
	float4 HighDetailRange[2] : packoffset(c0);  // loaded cells center in xy, size in zw
	float4 FogParam : packoffset(c2);
	float4 FogNearColor : packoffset(c3);
	float4 FogFarColor : packoffset(c4);
#	endif  // VR
};

cbuffer PerMaterial : register(b1)
{
	float4 LeftEyeCenter : packoffset(c0);
	float4 RightEyeCenter : packoffset(c1);
	float4 TexcoordOffset : packoffset(c2);
};

cbuffer PerGeometry : register(b2)
{
#	if !defined(VR)
	row_major float3x4 World[1] : packoffset(c0);
	row_major float3x4 PreviousWorld[1] : packoffset(c3);
	float4 EyePosition[1] : packoffset(c6);
	float4 LandBlendParams : packoffset(c7);  // offset in xy, gridPosition in yw
	float4 TreeParams : packoffset(c8);       // wind magnitude in y, amplitude in z, leaf frequency in w
	float2 WindTimers : packoffset(c9);
	row_major float3x4 TextureProj[1] : packoffset(c10);
	float IndexScale : packoffset(c13);
	float4 WorldMapOverlayParameters : packoffset(c14);
#	else   // VR has 49 vs 30 entries
	row_major float3x4 World[2] : packoffset(c0);
	row_major float3x4 PreviousWorld[2] : packoffset(c6);
	float4 EyePosition[2] : packoffset(c12);
	float4 LandBlendParams : packoffset(c14);  // offset in xy, gridPosition in yw
	float4 TreeParams : packoffset(c15);       // wind magnitude in y, amplitude in z, leaf frequency in w
	float2 WindTimers : packoffset(c16);
	row_major float3x4 TextureProj[2] : packoffset(c17);
	float IndexScale : packoffset(c23);
	float4 WorldMapOverlayParameters : packoffset(c24);
#	endif  // VR
};

#	if defined(EM_VT_BAKE)
#		include "ExtendedMaterials/ExtendedMaterialsLodTerrain.hlsli"
#	endif

cbuffer VS_PerFrame : register(b12)
{
#	if !defined(VR)
	row_major float3x3 ScreenProj[1] : packoffset(c0);
	row_major float4x4 Proj[1] : packoffset(c4);
	row_major float4x4 ViewProj[1] : packoffset(c8);
#		if defined(SKINNED)
	float3 BonesPivot[1] : packoffset(c40);
	float3 PreviousBonesPivot[1] : packoffset(c41);
#		else
	float3 CameraPosAdjust[1] : packoffset(c40);
	float3 CameraPreviousPosAdjust[1] : packoffset(c41);
#		endif  // SKINNED
#	else
	row_major float3x3 ScreenProj[2] : packoffset(c0);
	row_major float4x4 Proj[2] : packoffset(c8);
	row_major float4x4 ViewProj[2] : packoffset(c16);
#		if defined(SKINNED)
	float3 BonesPivot[2] : packoffset(c80);
	float3 PreviousBonesPivot[2] : packoffset(c82);
#		else
	float3 CameraPosAdjust[2] : packoffset(c80);
	float3 CameraPreviousPosAdjust[2] : packoffset(c82);
#		endif  // SKINNED
#	endif      // VR
};

#	if defined(TREE_ANIM)
float2 GetTreeShiftVector(float4 position, float4 color, float2 animationStrength)
{
	precise float4 tmp1 = (TreeParams.w * TreeParams.y).xxxx * WindTimers.xxyy;
	precise float4 tmp2 = float4(0.1, 0.25, 0.1, 0.25) * tmp1 + dot(position.xyz, 1.0.xxx).xxxx;
	precise float4 tmp3 = abs(-1.0.xxxx + 2.0.xxxx * frac(0.5.xxxx + tmp2.xyzw));
	precise float4 tmp4 = (tmp3 * tmp3) * (3.0.xxxx - 2.0.xxxx * tmp3);
	return (tmp4.xz + 0.1.xx * tmp4.yw) * color.w.xx * animationStrength;
}
#	endif  // TREE_ANIM

#	if defined(TREE_WIND) && defined(VC) && !defined(TREE_ANIM) && !defined(LOD) && !defined(LODLANDSCAPE) && !defined(LANDSCAPE) && !defined(SKINNED) && !defined(EYE)
#		define TREE_WIND_VS
#		include "TreeWind/TreeWind.hlsli"
#	endif

#	if defined(EXTENDED_MATERIALS) && defined(EM_TERRAIN_VT) && (defined(LODLANDSCAPE) || defined(LODLANDNOISE)) && !defined(WORLD_MAP)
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

	precise float4 inputPosition = float4(input.Position.xyz, 1.0);

	uint eyeIndex = Stereo::GetEyeIndexVS(
#	if defined(VR)
		input.InstanceID
#	endif
	);
#	if defined(SKINNED)
	precise int4 actualIndices = 765.01.xxxx * input.BoneIndices.xyzw;
	float3x4 previousWorldMatrix =
		Skinned::GetBoneTransformMatrix(PreviousBones, actualIndices, PreviousBonesPivot[eyeIndex], input.BoneWeights);
	float3x4 worldMatrix =
		Skinned::GetBoneTransformMatrix(Bones, actualIndices, BonesPivot[eyeIndex], input.BoneWeights);
#	else
	float3x4 previousWorldMatrix = PreviousWorld[eyeIndex];
	float3x4 worldMatrix = World[eyeIndex];
#	endif
#	if defined(LODOBJECTS) || defined(LODOBJECTSHD)
	const bool treeBendEnabled = false;
#	else
	const bool treeBendEnabled = (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::TreeBend) != 0;
#	endif
	TreeWind::Sample treeWindSample;
	treeWindSample.trunkVelocity = 0.0.xxx;
	treeWindSample.leafAnimationStrength = 0.0;
	TreeWind::Sample previousTreeWindSample;
	previousTreeWindSample.trunkVelocity = 0.0.xxx;
	previousTreeWindSample.leafAnimationStrength = 0.0;
	if (treeBendEnabled) {
#	if defined(SKINNED)
		float3 currentTreeWorldOffset = BonesPivot[eyeIndex].xyz;
		float3 previousTreeWorldOffset = PreviousBonesPivot[eyeIndex].xyz;
#	else
		float3 currentTreeWorldOffset = CameraPosAdjust[eyeIndex].xyz;
		float3 previousTreeWorldOffset = CameraPreviousPosAdjust[eyeIndex].xyz;
#	endif
		TreeWind::SamplePositions currentTreeSamplePositions =
			TreeWind::BuildSamplePositions(worldMatrix, currentTreeWorldOffset);
		TreeWind::SamplePositions previousTreeSamplePositions =
			TreeWind::BuildSamplePositions(previousWorldMatrix, previousTreeWorldOffset);
		float2 treeTransientInfluence = float2(
			Permutation::TreeTransientWindInfluence, Permutation::TreeLeafTransientWindInfluence);
#	if defined(TREE_ANIM)
#		if defined(SKINNED)
		float3 currentLeafWorldPosition =
			mul(inputPosition, transpose(worldMatrix)).xyz + BonesPivot[eyeIndex].xyz;
		float3 previousLeafWorldPosition =
			mul(inputPosition, transpose(previousWorldMatrix)).xyz + PreviousBonesPivot[eyeIndex].xyz;
#		else
		float3 currentLeafWorldPosition =
			mul(World[eyeIndex], inputPosition).xyz + currentTreeWorldOffset;
		float3 previousLeafWorldPosition =
			mul(PreviousWorld[eyeIndex], inputPosition).xyz + previousTreeWorldOffset;
#		endif
		treeWindSample = TreeWind::SampleCurrent(
			currentTreeSamplePositions, currentLeafWorldPosition,
			treeTransientInfluence);
		previousTreeWindSample = TreeWind::SamplePrevious(
			previousTreeSamplePositions, previousLeafWorldPosition,
			treeTransientInfluence);
#	else
		treeWindSample = TreeWind::SampleCurrent(
			currentTreeSamplePositions, treeTransientInfluence);
		previousTreeWindSample = TreeWind::SamplePrevious(
			previousTreeSamplePositions, treeTransientInfluence);
#	endif
	}
#	if defined(EM_LOD_TERRAIN_VS)
	{
		// LOD meshes carry simplified, rounded heights, so where they meet the loaded cells their edge steps away from
		// the loaded land's. A vertex near the camera takes its height from the LAND data (LodTerrainSnap), so a
		// boundary vertex on the 128-unit LAND grid lands on the loaded land's edge. The vanilla drop below still sinks
		// the vertices inside the loaded cells. Utility.hlsl mirrors this for the depth prepass.
		// shortcut: between LOD edge vertices coarser than the grid the LOD edge stays a chord of the loaded land's;
		// add a skirt if those slivers show.
		inputPosition.z += LodTerrainSnap(mul(World[eyeIndex], inputPosition).xyz, eyeIndex) * rcp(World[eyeIndex][2][2]);
	}
#	endif
#	if defined(LODLANDNOISE) || defined(LODLANDSCAPE)
	inputPosition = LodLandscape::AdjustLodLandscapeVertexPositionMS(inputPosition, float4x4(World[eyeIndex], float4(0, 0, 0, 1)), HighDetailRange[eyeIndex]);
#	endif  // defined(LODLANDNOISE) || defined(LODLANDSCAPE)                                                                   \

	precise float4 previousInputPosition = inputPosition;

#	if defined(FUR_SHELLS)
	const float furShell = FurShells::GetShell(FurShells::GetShellIndex(input.InstanceID));
	const float4 furRootPosition = inputPosition;
#		if defined(MODELSPACENORMALS)
	const float3 furNormal = FurShells::GetModelNormal(input.TexCoord0.xy * TexcoordOffset.zw + TexcoordOffset.xy);
#		else
	const float3 furNormal = input.Normal.xyz * 2.0 - 1.0;
#		endif
	const float3 furOffset = furNormal * (FurShells::Length * FurShells::GetWetLength(GetFurWet()) * furShell);
	inputPosition.xyz += furOffset;
	previousInputPosition.xyz += furOffset;
#	endif

#	if defined(TREE_ANIM)
	float2 leafAnimationStrength = TreeParams.z.xx;
	if (treeBendEnabled) {
		leafAnimationStrength = float2(
			treeWindSample.leafAnimationStrength,
			previousTreeWindSample.leafAnimationStrength);
	}
	precise float2 treeShiftVector = GetTreeShiftVector(
		input.Position, input.Color, leafAnimationStrength);
	float3 normal = -1.0.xxx + 2.0.xxx * input.Normal.xyz;

	inputPosition.xyz += normal.xyz * treeShiftVector.x;
	previousInputPosition.xyz += normal.xyz * treeShiftVector.y;
#	endif

#	if defined(TREE_WIND_VS)
	if (TreeLodWind::IsEnabled()) {
		float nearScale = TreeLodWind::GetNearScale(World[eyeIndex], input.Position.xyz);
		inputPosition.xy += TreeLodWind::GetOffset(input.Position.xyz, TreeLodWind::Wind.x, vertexID, nearScale);
		previousInputPosition.xy += TreeLodWind::GetOffset(input.Position.xyz, TreeLodWind::Wind.y, vertexID, nearScale);
	}
#	endif

#	if defined(SKINNED)
	precise float4 previousWorldPosition =
		float4(mul(previousInputPosition, transpose(previousWorldMatrix)), 1);

	precise float4 worldPosition = float4(mul(inputPosition, transpose(worldMatrix)), 1);
#	else   // !SKINNED
	precise float4 previousWorldPosition = float4(mul(PreviousWorld[eyeIndex], previousInputPosition), 1);
	precise float4 worldPosition = float4(mul(World[eyeIndex], inputPosition), 1);
#	endif  // SKINNED

#	if defined(FUR_SHELLS)
	const float furDroop = min(FurShells::Droop * FurShells::GetWetDroop(GetFurWet()) * furShell * furShell, FurShells::Length * FurShells::GetWetLength(GetFurWet()) * furShell);
#		if defined(SKINNED)
	const float3 furWorldVector = mul((float3x3)worldMatrix, furNormal);
#		else
	const float3 furWorldVector = mul((float3x3)World[eyeIndex], furNormal);
#		endif
	const float furWorldScale = length(furWorldVector);
	const float3 furWorldNormal = furWorldVector / max(furWorldScale, 1e-6);
	float3 furTouchDebug;
	const float3 furTouch = FurShells::GetTouchDisplacement(worldPosition.xyz + FurShells::TouchEye[eyeIndex].xyz, furWorldNormal, furShell, FurShells::Length * FurShells::GetWetLength(GetFurWet()), furTouchDebug);
	const float3 furBend = FurShells::LimitBend(FurShells::GetWindDisplacement(furWorldNormal, furShell) + FurShells::GetInertiaDisplacement(furShell, GetFurWet()), furShell, FurShells::GetWetLength(GetFurWet()), furWorldScale);
	const float3 furDisplacement = float3(0.0, 0.0, -furDroop) + furBend + furTouch;
	worldPosition.xyz += furDisplacement;
	previousWorldPosition.xyz += furDisplacement;
#		if defined(SKINNED)
	const float4 furRootViewPos = mul(ViewProj[eyeIndex], float4(mul(furRootPosition, transpose(worldMatrix)), 1));
#		else
	const float4 furRootViewPos = mul(ViewProj[eyeIndex], float4(mul(World[eyeIndex], furRootPosition), 1));
#		endif
#	endif

	float3x3 treeBendNormalTransform = (float3x3)Math::IdentityMatrix;
	if (treeBendEnabled) {
#	if defined(SKINNED)
		float3 restWorldPosition = mul(float4(input.Position.xyz, 1.0), transpose(worldMatrix));
		float3 previousRestWorldPosition = mul(float4(input.Position.xyz, 1.0), transpose(previousWorldMatrix));
#	else
		float3 restWorldPosition = mul(World[eyeIndex], float4(input.Position.xyz, 1.0)).xyz;
		float3 previousRestWorldPosition = mul(PreviousWorld[eyeIndex], float4(input.Position.xyz, 1.0)).xyz;
#	endif
		float3x3 previousTreeBendNormalTransform;
		worldPosition.xyz += TreeWind::GetWorldDisplacement(
			restWorldPosition, worldPosition.xyz, worldMatrix,
			treeWindSample.trunkVelocity.xy, treeBendNormalTransform);
		previousWorldPosition.xyz += TreeWind::GetWorldDisplacement(
			previousRestWorldPosition, previousWorldPosition.xyz, previousWorldMatrix,
			previousTreeWindSample.trunkVelocity.xy, previousTreeBendNormalTransform);
	}

	float4 viewPos;
#	if defined(SKINNED)
	viewPos = mul(ViewProj[eyeIndex], worldPosition);
#	else
	if (treeBendEnabled) {
		viewPos = mul(ViewProj[eyeIndex], worldPosition);
	} else {
		precise float4x4 world4x4 = float4x4(World[eyeIndex][0], World[eyeIndex][1], World[eyeIndex][2], float4(0, 0, 0, 1));
		precise float4x4 modelView = mul(ViewProj[eyeIndex], world4x4);
		viewPos = mul(modelView, inputPosition);
#		if defined(FUR_SHELLS)
		viewPos += mul(ViewProj[eyeIndex], float4(furDisplacement, 0.0));
#		endif
	}
#	endif

	const bool reverseProjection = FrameBuffer::IsReverseProjection(Proj[eyeIndex]);
	vsout.Position = viewPos;

#	if defined(LODLANDNOISE) || defined(LODLANDSCAPE)
	float lodDepthBias = min(1, 1e-4 * max(0, FrameBuffer::ToStandardClipZ(viewPos, reverseProjection) - LodLandscape::DepthBiasStart)) * 0.5;
	vsout.Position = FrameBuffer::OffsetClipDepth(vsout.Position, lodDepthBias, reverseProjection);
#	endif

	float2 uv = input.TexCoord0.xy * TexcoordOffset.zw + TexcoordOffset.xy;
#	if defined(LANDSCAPE)
	vsout.TexCoord0.zw = (uv * 0.010416667.xx + LandBlendParams.xy) * float2(1, -1) + float2(0, 1);
#	elif defined(PROJECTED_UV) && !defined(SKINNED)
	vsout.TexCoord0.z = mul(TextureProj[eyeIndex][0], inputPosition);
	vsout.TexCoord0.w = mul(TextureProj[eyeIndex][1], inputPosition);
#	endif
	vsout.TexCoord0.xy = uv;
#	if defined(SSPP_ACTOR_COATINGS) && defined(SKINNED)
	vsout.CoatingPosition = CoatingBindPosition(input.VertexID, input.Position.xyz);
#	elif defined(SSPP_ACTOR_COATINGS)
	vsout.CoatingPosition = input.Position.xyz;
#	endif

#	if defined(WORLD_MAP)
	vsout.InputPosition.xyz = WorldMapOverlayParameters.xyz + worldPosition.xyz;
#	endif

#	if defined(SKINNED)
	float3x3 boneRSMatrix = Skinned::GetBoneRSMatrix(Bones, actualIndices, input.BoneWeights);
#	endif

#	if !defined(MODELSPACENORMALS)
	float3x3 tbn = float3x3(
		float3(input.Position.w, input.Normal.w * 2 - 1, input.Bitangent.w * 2 - 1),
		input.Bitangent.xyz * 2.0.xxx + -1.0.xxx,
		input.Normal.xyz * 2.0.xxx + -1.0.xxx);
	float3x3 tbnTr = transpose(tbn);

#		if defined(SKINNED)
	float3x3 worldTbnTr = transpose(mul(transpose(tbnTr), transpose(boneRSMatrix)));
	float3x3 worldTbnTrTr = transpose(worldTbnTr);
	worldTbnTrTr[0] = normalize(worldTbnTrTr[0]);
	worldTbnTrTr[1] = normalize(worldTbnTrTr[1]);
	worldTbnTrTr[2] = normalize(worldTbnTrTr[2]);
	worldTbnTr = transpose(worldTbnTrTr);
	vsout.TBN0.xyz = worldTbnTr[0];
	vsout.TBN1.xyz = worldTbnTr[1];
	vsout.TBN2.xyz = worldTbnTr[2];
#		else
	vsout.TBN0.xyz = mul(tbn, World[eyeIndex][0].xyz);
	vsout.TBN1.xyz = mul(tbn, World[eyeIndex][1].xyz);
	vsout.TBN2.xyz = mul(tbn, World[eyeIndex][2].xyz);
	float3x3 tempTbnTr = transpose(float3x3(vsout.TBN0.xyz, vsout.TBN1.xyz, vsout.TBN2.xyz));
	tempTbnTr[0] = normalize(tempTbnTr[0]);
	tempTbnTr[1] = normalize(tempTbnTr[1]);
	tempTbnTr[2] = normalize(tempTbnTr[2]);
	tempTbnTr = transpose(tempTbnTr);
	vsout.TBN0.xyz = tempTbnTr[0];
	vsout.TBN1.xyz = tempTbnTr[1];
	vsout.TBN2.xyz = tempTbnTr[2];
#		endif
#	elif defined(SKINNED)
	float3x3 boneRSMatrixTr = transpose(boneRSMatrix);
	float3x3 worldTbnTr = transpose(float3x3(normalize(boneRSMatrixTr[0]),
		normalize(boneRSMatrixTr[1]), normalize(boneRSMatrixTr[2])));

	vsout.TBN0.xyz = worldTbnTr[0];
	vsout.TBN1.xyz = worldTbnTr[1];
	vsout.TBN2.xyz = worldTbnTr[2];
#	endif
#	if defined(SKINNED) || !defined(MODELSPACENORMALS)
	if (treeBendEnabled) {
		float3x3 bentTbn = mul(treeBendNormalTransform,
			float3x3(vsout.TBN0.xyz, vsout.TBN1.xyz, vsout.TBN2.xyz));
		vsout.TBN0.xyz = bentTbn[0];
		vsout.TBN1.xyz = bentTbn[1];
		vsout.TBN2.xyz = bentTbn[2];
	}
#	endif

#	if defined(LANDSCAPE)
	vsout.LandBlendWeights1 = input.LandBlendWeights1;
	// w carried the vanilla LOD blend ring weight; MTLandLODBlend draws as MTLand (State.cpp), so nothing reads it.
	vsout.LandBlendWeights2 = float4(input.LandBlendWeights2.xyz, 0.0);
#		if defined(SNOW_DEFORMATION)
	// The domain shader writes the packed-snow amount here; zero keeps landscape it does not displace untinted.
	vsout.LandBlendWeights2.z = 0;
#		endif
#	elif defined(PROJECTED_UV) && !defined(SKINNED)
#		if defined(ENVMAP)
	vsout.TexProj = TextureProj[eyeIndex][2].xyz;
#		else
	float3x3 texProjWorld3x3 = float3x3(World[eyeIndex][0].xyz, World[eyeIndex][1].xyz, World[eyeIndex][2].xyz);
	vsout.TexProj = mul(texProjWorld3x3, TextureProj[eyeIndex][2].xyz);
#		endif
#	endif

#	if defined(EYE)
	precise float4 modelEyeCenter = float4(LeftEyeCenter.xyz + input.EyeParameter.xxx * (RightEyeCenter.xyz - LeftEyeCenter.xyz), 1);
	vsout.EyeNormal.xyz = normalize(worldPosition.xyz - mul(modelEyeCenter, transpose(worldMatrix)));
#	endif  // EYE

	vsout.WorldPosition = worldPosition;
	vsout.PreviousWorldPosition = previousWorldPosition;

#	if defined(VC)
	vsout.Color = input.Color;
#	else
	vsout.Color = 1.0.xxxx;
#	endif  // VC

	float fogColorParam = min(FogParam.w,
		exp2(FogParam.z * log2(saturate(length(FrameBuffer::ToStandardClip(viewPos, reverseProjection)) * FogParam.y - FogParam.x))));

	vsout.FogParam.xyz = lerp(FogNearColor.xyz, FogFarColor.xyz, fogColorParam);
	vsout.FogParam.w = fogColorParam;

#	if defined(VR)
	Stereo::VR_OUTPUT VRout = Stereo::GetVRVSOutput(vsout.Position, eyeIndex);
	vsout.Position = VRout.VRPosition;
	vsout.ClipDistance.x = VRout.ClipDistance;
	vsout.CullDistance.x = VRout.CullDistance;
#	endif  // VR

#	if defined(LANDSCAPE) && defined(SNOW_DEFORMATION)
	vsout.WorldPosition.w = 0.0;
	vsout.PreviousWorldPosition.w = 0.0;
	vsout.ModelPosition = float4(input.Position.xyz, 0.0);  // Non-tessellated draws never reveal snow.
#	else
	vsout.ModelPosition = input.Position.xyz;
#	endif

#	if defined(FUR_SHELLS)
	vsout.FurShell = furShell;
	vsout.FurRoot = furRootViewPos;
	vsout.FurTouch = furTouchDebug;
#	endif

#	if defined(EM_VT_BAKE)
	// Extended Materials terrain virtual texture bake: the landscape seen from above, drawn into the
	// scratch tile of the page being baked (VTBakeRect: xy tile minimum minus the camera, zw tile size,
	// world units). Tile row 0 is the minimum y, as TerrainVTLodBake.ps.hlsl and TerrainVT::Sample read it.
	const float2 tileUV = (worldPosition.xy - VTBakeRect.xy) * rcp(VTBakeRect.zw);
	vsout.Position = float4(tileUV.x * 2.0 - 1.0, 1.0 - tileUV.y * 2.0, 0.5, 1.0);
#		if defined(VR)
	// The tile is relative to the left eye, so the right eye's instance is culled.
	vsout.ClipDistance.x = 1.0;
	vsout.CullDistance.x = eyeIndex == 0 ? 1.0 : -1.0;
#		endif
#	endif

	return vsout;
}
#endif  // VSHADER

typedef VS_OUTPUT PS_INPUT;

#if defined(TERRAIN_BLENDING)
// Terrain Blending is loaded; objects only read its settings, so they keep this after the undef below.
#	define TERRAIN_BLENDING_OBJECTS
namespace TerrainBlending
{
	static const float ObjectNormalBlendDepth = 10.0;
	static const float BlendedDepthQuantizationStep = 1.0 / 65535.0;
	static const float MinimumBlendedNormalLengthSquared = 1e-6;
}
#endif
// With the terrain virtual texture objects fade into the ground themselves (EM_TERRAIN_VT_OBJECTS), and terrain draws opaque.
#if !defined(LANDSCAPE) || defined(EM_TERRAIN_VT)
#	undef TERRAIN_BLENDING
#endif

#if defined(DEFERRED)
struct PS_OUTPUT
{
	float4 Diffuse: SV_Target0;
	float4 MotionVectors: SV_Target1;
	float4 NormalGlossiness: SV_Target2;
	float4 Albedo: SV_Target3;
	float4 Specular: SV_Target4;
	float4 Reflectance: SV_Target5;
	float4 Masks: SV_Target6;
	float4 Masks2: SV_Target7;
};
#else
struct PS_OUTPUT
{
	float4 Diffuse: SV_Target0;
	float4 MotionVectors: SV_Target1;
	float4 NormalGlossiness: SV_Target2;
#	if defined(IBL)
	float4 ReflectionRadiance: SV_Target7;
#	endif
#	if defined(EYE)
	float4 Masks2: SV_Target3;
#	endif
};
#endif

#ifdef PSHADER

#	if defined(EXTENDED_MATERIALS) && defined(MULTI_LAYER_PARALLAX) && defined(PROJECTED_UV)
#		define PROJECTED_MLP
#	endif

// Preserve the shared vertex layout, but only request primitive IDs where actor coatings can bind.
#	if !defined(DEFERRED) || defined(HAIR) || defined(EYE)
#		undef SSPP_ACTOR_COATINGS
#	endif

SamplerState SampTerrainParallaxSampler : register(s1);

#	if defined(LANDSCAPE)

SamplerState SampColorSampler : register(s0);

#		define SampLandColor2Sampler SampColorSampler
#		define SampLandColor3Sampler SampColorSampler
#		define SampLandColor4Sampler SampColorSampler
#		define SampLandColor5Sampler SampColorSampler
#		define SampLandColor6Sampler SampColorSampler
#		define SampNormalSampler SampColorSampler
#		define SampLandNormal2Sampler SampColorSampler
#		define SampLandNormal3Sampler SampColorSampler
#		define SampLandNormal4Sampler SampColorSampler
#		define SampLandNormal5Sampler SampColorSampler
#		define SampLandNormal6Sampler SampColorSampler
#		define SampRMAOSSampler SampColorSampler
#		define SampLandRMAOS2Sampler SampColorSampler
#		define SampLandRMAOS3Sampler SampColorSampler
#		define SampLandRMAOS4Sampler SampColorSampler
#		define SampLandRMAOS5Sampler SampColorSampler
#		define SampLandRMAOS6Sampler SampColorSampler

#	else

SamplerState SampColorSampler : register(s0);

#		define SampNormalSampler SampColorSampler

#		if defined(MODELSPACENORMALS) && !defined(LODLANDNOISE)
SamplerState SampSpecularSampler : register(s2);
#		endif
#		if defined(FACEGEN)
SamplerState SampTintSampler : register(s3);
SamplerState SampDetailSampler : register(s4);
#		elif defined(PARALLAX)
SamplerState SampParallaxSampler : register(s3);
#		elif defined(PROJECTED_UV) && !defined(SPARKLE)
SamplerState SampProjDiffuseSampler : register(s3);
#		endif

#		if (defined(ENVMAP) || defined(MULTI_LAYER_PARALLAX) || defined(SNOW_FLAG) || defined(EYE)) && !defined(FACEGEN)
SamplerState SampEnvSampler : register(s4);
SamplerState SampEnvMaskSampler : register(s5);
#		endif

#		if defined(TRUE_PBR) && !defined(FACEGEN)
SamplerState SampParallaxSampler : register(s4);
#		endif
#		if defined(TRUE_PBR)
SamplerState SampRMAOSSampler : register(s5);
#		endif

SamplerState SampGlowSampler : register(s6);

#		if defined(PROJECTED_MLP)
// The inner layer shares the diffuse texture's material clamp and filtering.
#			define SampLayerSampler SampColorSampler
SamplerState SampProjNormalSampler : register(s8);
#		elif defined(MULTI_LAYER_PARALLAX)
SamplerState SampLayerSampler : register(s8);
#		elif defined(PROJECTED_UV) && !defined(SPARKLE)
SamplerState SampProjNormalSampler : register(s8);
#		endif

SamplerState SampBackLightSampler : register(s9);

#		if defined(PROJECTED_UV)
SamplerState SampProjDetailSampler : register(s10);
#		endif

SamplerState SampCharacterLightProjNoiseSampler : register(s11);
SamplerState SampRimSoftLightWorldMapOverlaySampler : register(s12);

#		if defined(WORLD_MAP) && (defined(LODLANDSCAPE) || defined(LODLANDNOISE))
SamplerState SampWorldMapOverlaySnowSampler : register(s13);
#		endif

#	endif

#	if defined(LODLANDNOISE)
SamplerState SampLandLodNoiseSampler : register(s15);
#	endif

#	if defined(LANDSCAPE)

Texture2D<float4> TexColorSampler : register(t0);
Texture2D<float4> TexLandColor2Sampler : register(t1);
Texture2D<float4> TexLandColor3Sampler : register(t2);
Texture2D<float4> TexLandColor4Sampler : register(t3);
Texture2D<float4> TexLandColor5Sampler : register(t4);
Texture2D<float4> TexLandColor6Sampler : register(t5);
Texture2D<float4> TexNormalSampler : register(t7);
Texture2D<float4> TexLandNormal2Sampler : register(t8);
Texture2D<float4> TexLandNormal3Sampler : register(t9);
Texture2D<float4> TexLandNormal4Sampler : register(t10);
Texture2D<float4> TexLandNormal5Sampler : register(t11);
Texture2D<float4> TexLandNormal6Sampler : register(t12);

Texture2D<float4> TexLandTHDisp0Sampler : register(t92);
Texture2D<float4> TexLandTHDisp1Sampler : register(t93);
Texture2D<float4> TexLandTHDisp2Sampler : register(t94);
Texture2D<float4> TexLandTHDisp3Sampler : register(t95);
Texture2D<float4> TexLandTHDisp4Sampler : register(t96);
Texture2D<float4> TexLandTHDisp5Sampler : register(t97);

#		if defined(TRUE_PBR)

Texture2D<float4> TexLandDisplacement0Sampler : register(t80);
Texture2D<float4> TexLandDisplacement1Sampler : register(t81);
Texture2D<float4> TexLandDisplacement2Sampler : register(t82);
Texture2D<float4> TexLandDisplacement3Sampler : register(t83);
Texture2D<float4> TexLandDisplacement4Sampler : register(t84);
Texture2D<float4> TexLandDisplacement5Sampler : register(t85);

Texture2D<float4> TexRMAOSSampler : register(t86);
Texture2D<float4> TexLandRMAOS2Sampler : register(t87);
Texture2D<float4> TexLandRMAOS3Sampler : register(t88);
Texture2D<float4> TexLandRMAOS4Sampler : register(t89);
Texture2D<float4> TexLandRMAOS5Sampler : register(t90);
Texture2D<float4> TexLandRMAOS6Sampler : register(t91);

#		endif

#	else

Texture2D<float4> TexColorSampler : register(t0);
Texture2D<float4> TexNormalSampler : register(t1);  // normal in xyz, glossiness in w if not modelspacenormal

#		if defined(MODELSPACENORMALS) && !defined(LODLANDNOISE)
Texture2D<float4> TexSpecularSampler : register(t2);
#		endif
#		if defined(FACEGEN)
Texture2D<float4> TexTintSampler : register(t3);
Texture2D<float4> TexDetailSampler : register(t4);
#		elif defined(PARALLAX)
Texture2D<float4> TexParallaxSampler : register(t3);
#		elif defined(PROJECTED_UV) && !defined(SPARKLE)
Texture2D<float4> TexProjDiffuseSampler : register(t3);
#		endif

#		if (defined(ENVMAP) || defined(MULTI_LAYER_PARALLAX) || defined(SNOW_FLAG) || defined(EYE)) && !defined(FACEGEN)
TextureCube<float4> TexEnvSampler : register(t4);
Texture2D<float4> TexEnvMaskSampler : register(t5);
#		endif

#		if defined(TRUE_PBR) && !defined(FACEGEN)
Texture2D<float4> TexParallaxSampler : register(t4);
#		endif
#		if defined(TRUE_PBR)
Texture2D<float4> TexRMAOSSampler : register(t5);
#		endif

Texture2D<float4> TexGlowSampler : register(t6);

#		if defined(PROJECTED_MLP)
Texture2D<float4> TexLayerSampler : register(t7);  // ExtendedMaterials::SetupMaterial
Texture2D<float4> TexProjNormalSampler : register(t8);
#		elif defined(MULTI_LAYER_PARALLAX)
Texture2D<float4> TexLayerSampler : register(t8);
#		elif defined(PROJECTED_UV) && !defined(SPARKLE)
Texture2D<float4> TexProjNormalSampler : register(t8);
#		endif

Texture2D<float4> TexBackLightSampler : register(t9);

#		if defined(PROJECTED_UV)
Texture2D<float4> TexProjDetail : register(t10);
#		endif

Texture2D<float4> TexCharacterLightProjNoiseSampler : register(t11);
Texture2D<float4> TexRimSoftLightWorldMapOverlaySampler : register(t12);

#		if defined(WORLD_MAP) && (defined(LODLANDSCAPE) || defined(LODLANDNOISE))
Texture2D<float4> TexWorldMapOverlaySnowSampler : register(t13);
#		endif

#	endif

#	if defined(LODLANDNOISE)
Texture2D<float4> TexLandLodNoiseSampler : register(t15);
#	endif

Texture2D<float4> TexShadowMaskSampler : register(t14);

#	if defined(HAIR) && !defined(DEFERRED)
Texture2D<float3> TexDeferredMasks : register(t58);   // y: directional shadow the deferred hair pass computed
Texture2D<float2> TexDeferredMasks2 : register(t59);  // y: material category
#	endif

#	if defined(SKIN) && defined(CS_SKIN)
Texture2D<float4> TexSkinExtraSampler : register(t71);
Texture2D<float4> TexSkinWetnessSampler : register(t74);
#	endif

cbuffer PerTechnique : register(b0)
{
	float4 FogColor : packoffset(c0);           // Color in xyz, invFrameBufferRange in w
	float4 ColourOutputClamp : packoffset(c1);  // fLightingOutputColourClampPostLit in x, fLightingOutputColourClampPostEnv in y, fLightingOutputColourClampPostSpec in z
	float4 VPOSOffset : packoffset(c2);         // ???
};

cbuffer PerMaterial : register(b1)
{
	float4 LODTexParams : packoffset(c0);  // TerrainTexOffset in xy, LodBlendingEnabled in z
#	if !(defined(LANDSCAPE) && defined(TRUE_PBR))
	float4 TintColor : packoffset(c1);
	float4 EnvmapData : packoffset(c2);  // fEnvmapScale in x, 1 or 0 in y depending of if has envmask
	float4 ParallaxOccData : packoffset(c3);
	float4 SpecularColor : packoffset(c4);  // Shininess in w, color in xyz
	float4 SparkleParams : packoffset(c5);
	float4 MultiLayerParallaxData : packoffset(c6);  // Layer thickness in x, refraction scale in y, uv scale in zw
#	else
	float4 LandscapeTexture1GlintParameters : packoffset(c1);
	float4 LandscapeTexture2GlintParameters : packoffset(c2);
	float4 LandscapeTexture3GlintParameters : packoffset(c3);
	float4 LandscapeTexture4GlintParameters : packoffset(c4);
	float4 LandscapeTexture5GlintParameters : packoffset(c5);
	float4 LandscapeTexture6GlintParameters : packoffset(c6);
#	endif
	float4 LightingEffectParams : packoffset(c7);  // PBR balance, front/back specular weights, back roughness scale. Otherwise rolloff in x, rim power in y.
	float4 IBLParams : packoffset(c8);

#	if !defined(TRUE_PBR)
	float4 LandscapeTexture1to4IsSnow : packoffset(c9);
	float4 LandscapeTexture5to6IsSnow : packoffset(c10);  // bEnableSnowMask in z, inverse iLandscapeMultiNormalTilingFactor in w
	float4 LandscapeTexture1to4IsSpecPower : packoffset(c11);
	float4 LandscapeTexture5to6IsSpecPower : packoffset(c12);
	float4 SnowRimLightParameters : packoffset(c13);  // fSnowRimLightIntensity in x, fSnowGeometrySpecPower in y, fSnowNormalSpecPower in z, bEnableSnowRimLighting in w
#	endif

#	if defined(TRUE_PBR) && defined(LANDSCAPE)
	float3 LandscapeTexture2PBRParams : packoffset(c9);
	float3 LandscapeTexture3PBRParams : packoffset(c10);
	float3 LandscapeTexture4PBRParams : packoffset(c11);
	float3 LandscapeTexture5PBRParams : packoffset(c12);
	float3 LandscapeTexture6PBRParams : packoffset(c13);
#	endif

	float4 CharacterLightParams : packoffset(c14);
	// VR is [9] instead of [15]

	uint PBRFlags : packoffset(c15.x);
	float3 PBRParams1 : packoffset(c15.y);  // roughness scale, displacement scale, specular level
	float4 PBRParams2 : packoffset(c16);    // subsurface color, subsurface opacity

	float4 MaterialObjectRGBScale : packoffset(c17);  // projected material RGB scale, fuzz roughness (negative uses base roughness)
};

#	if defined(PBR_MATO)
cbuffer MaterialObject : register(b9)  // TruePBR.cpp MaterialObjectSlot
{
	float3 ProjectedColorScale;
	float ProjectedRoughness;
	float ProjectedSpecularLevel;
	uint ProjectedGlintEnabled;
	float4 ProjectedGlintParameters;
};
#	endif

cbuffer PerGeometry : register(b2)
{
#	if !defined(VR)
	float3 DirLightDirection : packoffset(c0);
	float3 DirLightColor : packoffset(c1);
	float4 ShadowLightMaskSelect : packoffset(c2);
	float4 MaterialData : packoffset(c3);  // envmapLODFade in x, specularLODFade in y, alpha in z
	float AlphaTestRef : packoffset(c4);
	float3 EmitColor : packoffset(c4.y);
	float4 ProjectedUVParams : packoffset(c6);
	float4 SSRParams : packoffset(c7);
	float4 WorldMapOverlayParametersPS : packoffset(c8);
	float4 ProjectedUVParams2 : packoffset(c9);
	float4 ProjectedUVParams3 : packoffset(c10);  // fProjectedUVDiffuseNormalTilingScale in x, fProjectedUVNormalDetailTilingScale in y, EnableProjectedNormals in w
	row_major float3x4 DirectionalAmbient : packoffset(c11);
	float4 AmbientSpecularTintAndFresnelPower : packoffset(c14);  // Fresnel power in z, color in xyz
	float4 PointLightPosition[7] : packoffset(c15);               // point light radius in w
	float4 PointLightColor[7] : packoffset(c22);
	float2 NumLightNumShadowLight : packoffset(c29);
#	else
	// VR is [49] instead of [30]
	float3 DirLightDirection : packoffset(c0);
	float4 UnknownPerGeometry[12] : packoffset(c1);
	float3 DirLightColor : packoffset(c13);
	float4 ShadowLightMaskSelect : packoffset(c14);
	float4 MaterialData : packoffset(c15);  // envmapLODFade in x, specularLODFade in y, alpha in z
	float AlphaTestRef : packoffset(c16);
	float3 EmitColor : packoffset(c16.y);
	float4 ProjectedUVParams : packoffset(c18);
	float4 SSRParams : packoffset(c19);
	float4 WorldMapOverlayParametersPS : packoffset(c20);
	float4 ProjectedUVParams2 : packoffset(c21);
	float4 ProjectedUVParams3 : packoffset(c22);  // fProjectedUVDiffuseNormalTilingScale in x,	fProjectedUVNormalDetailTilingScale in y, EnableProjectedNormals in w
	row_major float3x4 DirectionalAmbient : packoffset(c23);
	float4 AmbientSpecularTintAndFresnelPower : packoffset(c26);  // Fresnel power in z, color in xyz
	float4 PointLightPosition[14] : packoffset(c27);              // point light radius in w
	float4 PointLightColor[7] : packoffset(c41);
	float2 NumLightNumShadowLight : packoffset(c48);
#	endif  // VR
};

#	if !defined(VR)
cbuffer AlphaTestRefBuffer : register(b11)
{
	float AlphaTestRefRS : packoffset(c0);
}
#	endif

float GetSoftLightMultiplier(float angle)
{
	float softLightParam = saturate((LightingEffectParams.x + angle) / (1 + LightingEffectParams.x));
	float arg1 = (softLightParam * softLightParam) * (3 - 2 * softLightParam);
	float clampedAngle = saturate(angle);
	float arg2 = (clampedAngle * clampedAngle) * (3 - 2 * clampedAngle);
	float softLigtMul = saturate(arg1 - arg2);
	return softLigtMul;
}

float GetRimLightMultiplier(float3 V, float3 N, float backlight)
{
	float NdotV = saturate(dot(N, V));
	return exp2(LightingEffectParams.y * log2(1 - NdotV)) * backlight;
}

#	if !defined(TRUE_PBR)
float ProcessSparkleColor(float color)
{
	return SparkleParams.y > 0 ? exp2(SparkleParams.y * log2(min(1, abs(color)))) : 1.0;
}
#	endif

float3 TransformNormal(float3 normal)
{
	return normal * 2 + -1.0.xxx;
}

float GetLodLandBlendParameter(float3 color)
{
	float result = saturate(1.6666666 * (dot(color, 0.55.xxx) - 0.4));
	result = ((result * result) * (3 - result * 2));
#	if !defined(WORLD_MAP)
	result *= 0.8;
#	endif
	return result;
}

float GetLodLandBlendMultiplier(float parameter, float mask)
{
	return 0.8333333 * (parameter * (0.37 - mask) + mask) + 0.37;
}

#	if defined(LODLANDNOISE)
/// Noise multiplier of the decoded LOD diffuse. It is calibrated for the gamma-encoded one: on linear color the same factor would darken far less.
float3 GetLodLandNoiseMultiplier(float3 encodedColor, float2 uv)
{
	const float noise = TexLandLodNoiseSampler.Sample(SampLandLodNoiseSampler, uv * 3.0.xx).x;
	const float multiplier = GetLodLandBlendMultiplier(GetLodLandBlendParameter(encodedColor), noise);
	return ENABLE_LL ? Color::Diffuse(encodedColor * multiplier) / max(Color::Diffuse(encodedColor), EPSILON_DIVISION) : multiplier;
}
#	endif

#	if defined(FACEGEN)
float3 GetFacegenBaseColor(float3 rawBaseColor, float2 uv)
{
	float3 detailColor = Color::CompensateGammaInput(TexDetailSampler.Sample(SampDetailSampler, uv).xyz, Color::GameGamma);
	detailColor = float3(3.984375, 3.984375, 3.984375) * (float3(0.00392156886, 0, 0.00392156886) + detailColor);
	float3 tintColor = Color::CompensateGammaInput(TexTintSampler.Sample(SampTintSampler, uv).xyz, Color::GameGamma);
	tintColor = tintColor * rawBaseColor * 2.0.xxx;
	tintColor = tintColor - tintColor * rawBaseColor;
	return (rawBaseColor * rawBaseColor + tintColor) * detailColor;
}
#	endif

#	if defined(FACEGEN_RGB_TINT)
float3 GetFacegenRGBTintBaseColor(float3 rawBaseColor, float2 uv)
{
	float3 tintColor = Color::CompensateGammaInput(TintColor.xyz, Color::GameGamma) * rawBaseColor * 2.0.xxx;
	tintColor = tintColor - tintColor * rawBaseColor;
	return float3(1.01171875, 0.99609375, 1.01171875) * (rawBaseColor * rawBaseColor + tintColor);
}
#	endif

#	if defined(WORLD_MAP)
float3 GetWorldMapNormal(PS_INPUT input, float3 rawNormal, float3 baseColor)
{
	float3 normal = normalize(rawNormal);
#		if defined(MODELSPACENORMALS)
	float3 worldMapNormalSrc = normal.xyz;
#		else
	float3 worldMapNormalSrc = float3(input.TBN0.z, input.TBN1.z, input.TBN2.z);
#		endif
	float3 worldMapNormal = 7.0.xxx * (-0.2.xxx + abs(normalize(worldMapNormalSrc)));
	worldMapNormal = max(0.01.xxx, worldMapNormal * worldMapNormal * worldMapNormal);
	worldMapNormal /= dot(worldMapNormal, 1.0.xxx);
	float3 worldMapColor1 = TexRimSoftLightWorldMapOverlaySampler.Sample(SampRimSoftLightWorldMapOverlaySampler, WorldMapOverlayParametersPS.xx * input.InputPosition.yz).xyz;
	float3 worldMapColor2 = TexRimSoftLightWorldMapOverlaySampler.Sample(SampRimSoftLightWorldMapOverlaySampler, WorldMapOverlayParametersPS.xx * input.InputPosition.xz).xyz;
	float3 worldMapColor3 = TexRimSoftLightWorldMapOverlaySampler.Sample(SampRimSoftLightWorldMapOverlaySampler, WorldMapOverlayParametersPS.xx * input.InputPosition.xy).xyz;
#		if defined(LODLANDNOISE) || defined(LODLANDSCAPE)
	float3 worldMapSnowColor1 = TexWorldMapOverlaySnowSampler.Sample(SampWorldMapOverlaySnowSampler, WorldMapOverlayParametersPS.ww * input.InputPosition.yz).xyz;
	float3 worldMapSnowColor2 = TexWorldMapOverlaySnowSampler.Sample(SampWorldMapOverlaySnowSampler, WorldMapOverlayParametersPS.ww * input.InputPosition.xz).xyz;
	float3 worldMapSnowColor3 = TexWorldMapOverlaySnowSampler.Sample(SampWorldMapOverlaySnowSampler, WorldMapOverlayParametersPS.ww * input.InputPosition.xy).xyz;
#		endif
	float3 worldMapColor = worldMapNormal.xxx * worldMapColor1 + worldMapNormal.yyy * worldMapColor2 + worldMapNormal.zzz * worldMapColor3;
#		if defined(LODLANDNOISE) || defined(LODLANDSCAPE)
	float3 worldMapSnowColor = worldMapSnowColor1 * worldMapNormal.xxx + worldMapSnowColor2 * worldMapNormal.yyy + worldMapSnowColor3 * worldMapNormal.zzz;
	float snowMultiplier = GetLodLandBlendParameter(baseColor);
	worldMapColor = snowMultiplier * (worldMapSnowColor - worldMapColor) + worldMapColor;
#		endif
	worldMapColor = normalize(2.0.xxx * (-0.5.xxx + (worldMapColor)));
#		if defined(LODLANDNOISE) || defined(LODLANDSCAPE)
	float worldMapLandTmp = saturate(19.9999962 * (rawNormal.z - 0.95));
	worldMapLandTmp = saturate(-(worldMapLandTmp * worldMapLandTmp) * (worldMapLandTmp * -2 + 3) + 1.5);
	float3 worldMapLandTmp1 = normalize(normal.zxy * float3(1, 0, 0) - normal.yzx * float3(0, 0, 1));
	float3 worldMapLandTmp2 = normalize(worldMapLandTmp1.yzx * normal.zxy - worldMapLandTmp1.zxy * normal.yzx);
	float3 worldMapLandTmp3 = normalize(worldMapColor.xxx * worldMapLandTmp1 + worldMapColor.yyy * worldMapLandTmp2 + worldMapColor.zzz * normal.xyz);
	float worldMapLandTmp4 = dot(worldMapLandTmp3, worldMapLandTmp3);
	if (worldMapLandTmp4 > 0.999 && worldMapLandTmp4 < 1.001) {
		normal.xyz = worldMapLandTmp * (worldMapLandTmp3 - normal.xyz) + normal.xyz;
	}
#		else
	normal.xyz = normalize(
		WorldMapOverlayParametersPS.zzz * (rawNormal.xyz - worldMapColor.xyz) + worldMapColor.xyz);
#		endif
	return normal;
}

float3 GetWorldMapBaseColor(float3 originalBaseColor, float3 rawBaseColor, float texProjTmp)
{
#		if defined(LODOBJECTS) && !defined(PROJECTED_UV)
	return rawBaseColor;
#		endif
#		if defined(LODLANDSCAPE) || defined(LODOBJECTSHD) || defined(LODLANDNOISE)
	float lodMultiplier = GetLodLandBlendParameter(originalBaseColor.xyz);
#		elif defined(LODOBJECTS) && defined(PROJECTED_UV)
	float lodMultiplier = saturate(10 * texProjTmp);
#		else
	float lodMultiplier = 1;
#		endif
#		if defined(LODOBJECTS)
	float4 lodColorMul = lodMultiplier.xxxx * float4(0.269999981, 0.281000018, 0.441000015, 0.441000015) + float4(0.0780000091, 0.09799999, -0.0349999964, 0.465000004);
	float4 lodColor = lodColorMul.xyzw * 2.0.xxxx;
	lodColor.xyz = Color::Diffuse(lodColor.xyz);
	bool useLodColorZ = lodColorMul.w > 0.5;
	lodColor.xyz = max(lodColor.xyz, rawBaseColor.xyz);
	lodColor.w = useLodColorZ ? lodColor.z : min(lodColor.w, rawBaseColor.z);
	return (0.5 * lodMultiplier).xxx * (lodColor.xyw - rawBaseColor.xyz) + rawBaseColor;
#		else
	float4 lodColorMul = lodMultiplier.xxxx * float4(0.199999988, 0.441000015, 0.269999981, 0.281000018) + float4(0.300000012, 0.465000004, 0.0780000091, 0.09799999);
	float3 lodColor = lodColorMul.zwy * 2.0.xxx;
	lodColor.xyz = Color::Diffuse(lodColor.xyz);
	lodColor.xy = max(lodColor.xy, rawBaseColor.xy);
	lodColor.z = lodColorMul.y > 0.5 ? max((lodMultiplier * 0.441 + -0.0349999964) * 2, rawBaseColor.z) : min(lodColor.z, rawBaseColor.z);
	return lodColorMul.xxx * (lodColor - rawBaseColor.xyz) + rawBaseColor;
#		endif
}
#	endif

// Decided before LOD drops EXTENDED_MATERIALS: LOD land keeps the Extended Materials terrain virtual texture.
#	if defined(EXTENDED_MATERIALS) && defined(EM_TERRAIN_VT) && (defined(LODLANDSCAPE) || defined(LODLANDNOISE)) && !defined(WORLD_MAP)
#		define EM_LOD_TERRAIN
#	endif

#	if defined(LOD)
#		undef EXTENDED_MATERIALS
#		undef WATER_BLENDING
#		undef LIGHT_LIMIT_FIX
#		undef WETNESS_EFFECTS
#		undef DYNAMIC_CUBEMAPS
#		undef WATER_EFFECTS
#	endif

#	if defined(WORLD_MAP)
#		undef CLOUD_SHADOWS
#		undef SKYLIGHTING
#	endif

#	if defined(SKYLIGHTING)
#		define SKYLIGHTING_SHADOW_VIS
#	endif

#	include "Common/LightingCommon.hlsli"
#	if defined(RAYTRACED_ILLUMINATION)
#		include "Common/IlluminationMaterialFlags.hlsli"
#	endif
#	if defined(RAYTRACED_ILLUMINATION) && defined(DEFERRED) && !defined(TRUE_PBR)
#		include "Common/RaytracedIllumination.hlsli"
#	endif
#	if defined(RAYTRACED_ILLUMINATION) && !defined(DEFERRED)
#		include "Common/ForwardIllumination.hlsli"
#	endif
#	if defined(RAYTRACED_ILLUMINATION) && defined(DEFERRED) && !defined(TRUE_PBR) && !defined(SKINNED) && !defined(SKIN) && !defined(EYE) && !defined(HAIR) && !defined(WORLD_MAP)
#		define ILLUMINATION_WINTER
#		include "Common/IlluminationWinter.hlsli"
#	endif
#	if defined(RAYTRACED_ILLUMINATION) && defined(NATIVE_LLF) && defined(LIGHT_LIMIT_FIX) && defined(DEFERRED) && !defined(LOD) && !defined(EM_VT_BAKE)
#		define ILLUMINATION_PRIMARY_RECEIVER
// Skinned armor can still be an opaque receiver.
#		if !defined(SKIN) && !defined(EYE) && !defined(HAIR) && !defined(FUR_SHELLS) && !defined(TREE_ANIM) && !defined(LANDSCAPE) && !defined(LODLANDSCAPE) && \
			!defined(TRUE_PBR) && !defined(PBR_MATO) && !defined(DO_ALPHA_TEST) && !defined(DEPTH_WRITE_DECALS) && !defined(ANISO_LIGHTING) && \
			!defined(MULTI_LAYER_PARALLAX) && !defined(PROJECTED_UV) && !defined(SPARKLE)
#			define ILLUMINATION_DIRECT_RECEIVER
#		endif
#	endif
#	ifdef SSPP_ACTOR_COATINGS
#		include "ScreenSpacePhysicalParticles/Actors/ActorCoatingMaterial.hlsli"
#	endif

#	if defined(WATER_EFFECTS)
#		include "WaterEffects/WaterCaustics.hlsli"
#	endif

#	if defined(EYE)
#		undef WETNESS_EFFECTS
#	endif

#	if defined(EXTENDED_MATERIALS) && !defined(LOD) && (defined(PARALLAX) || defined(LANDSCAPE) || defined(ENVMAP) || defined(TRUE_PBR))
#		define EMAT
#	endif

// Loaded terrain reads its colour, normal and material from the terrain virtual texture.
#	if defined(EMAT) && defined(LANDSCAPE) && defined(EM_TERRAIN_VT)
#		define EM_TERRAIN_VT_LAND
#	endif

// Terrain Blending through the terrain virtual texture: static objects fade into the ground material they stand on.
// Actors walk over the ground, so skinned meshes keep their own. Skinned tangent-space meshes reach the pixel shader
// without SKINNED; TerrainBlending flags those, and loose items, TerrainNoBlend per draw.
#	if defined(TERRAIN_BLENDING_OBJECTS) && defined(EM_TERRAIN_VT) && !defined(LANDSCAPE) && !defined(LODLANDSCAPE) && !defined(LOD) && !defined(SKINNED) && !defined(FUR_SHELLS)
#		define EM_TERRAIN_VT_OBJECTS
// World units above the ground over which an object fades into it.
#		define EM_TERRAIN_OBJECT_BLEND 12.0
#	endif

#	if defined(EMAT) && (defined(ENVMAP) || defined(MULTI_LAYER_PARALLAX) || defined(EYE))
#		define EMAT_ENVMAP
#	endif

#	if defined(DYNAMIC_CUBEMAPS)
#		include "DynamicCubemaps/DynamicCubemaps.hlsli"
#	endif

#	if defined(TRUE_PBR) || defined(PBR_MATO)
#		include "Common/PBR.hlsli"
#	endif

#	if defined(LANDSCAPE)
#		include "Common/LandscapeSeams.hlsli"
#	endif

#	if defined(LANDSCAPE) && defined(SNOW_DEFORMATION)
#		include "SnowDeformation/PackedSnow.hlsli"
#		include "SnowDeformation/Surface.hlsli"
#	endif

#	if defined(EMAT)
#		include "ExtendedMaterials/ExtendedMaterials.hlsli"
#	endif

#	if defined(SCREEN_SPACE_SHADOWS)
#		include "ScreenSpaceShadows/ScreenSpaceShadows.hlsli"
#	endif

#	if defined(TREE_ANIM) && defined(WETNESS_EFFECTS)
#		define SIMPLE_TREE_WETNESS
#		undef WETNESS_EFFECTS
#	endif

#	if defined(WETNESS_EFFECTS) && !defined(HAIR) && !defined(EYE) && !defined(LANDSCAPE)
#		define CHARACTER_RAIN_SURFACE
#	endif
#	if defined(WETNESS_EFFECTS)
#		include "WetnessEffects/WetnessEffects.hlsli"
#		if defined(CHARACTER_RAIN_SURFACE)
#			include "WetnessEffects/CharacterRainSpots.hlsli"
#		endif
#	endif

#	if defined(TERRAIN_BLENDING)
#		include "TerrainBlending/TerrainBlending.hlsli"
#	endif

#	if defined(LODOBJECTS) || defined(LODOBJECTSHD) || defined(LODLANDSCAPE)
static const uint RuntimeLightingFlags = 0;
#	elif defined(LANDSCAPE)
static const uint RuntimeLightingFlags = Permutation::LightingFlags::Specular;
#	else
static const uint RuntimeLightingFlags = Permutation::LightingFlags::Specular | Permutation::LightingFlags::SoftLighting | Permutation::LightingFlags::RimLighting | Permutation::LightingFlags::BackLighting;
#	endif

bool HasLightingFlag(uint flag)
{
	uint flags = Permutation::PixelShaderDescriptor & RuntimeLightingFlags;
#	if defined(SPECULAR)
	flags |= Permutation::LightingFlags::Specular;
#	endif
#	if defined(SOFT_LIGHTING)
	flags |= Permutation::LightingFlags::SoftLighting;
#	endif
#	if defined(RIM_LIGHTING)
	flags |= Permutation::LightingFlags::RimLighting;
#	endif
#	if defined(BACK_LIGHTING)
	flags |= Permutation::LightingFlags::BackLighting;
#	endif
	return flags & flag;
}

bool HasSpecular()
{
#	if defined(EM_LOD_TERRAIN)
	// Terrain pages carry the land's gloss and specular power; elsewhere LOD land's glossiness is 0.
	return true;
#	endif
	return HasLightingFlag(Permutation::LightingFlags::Specular);
}

bool HasSoftLighting()
{
#	if defined(EYE) || (defined(SSS) && defined(SKIN) && defined(DEFERRED))
	return false;
#	else
	return HasLightingFlag(Permutation::LightingFlags::SoftLighting);
#	endif
}

bool HasRimLighting()
{
#	if defined(EYE)
	return false;
#	else
	return HasLightingFlag(Permutation::LightingFlags::RimLighting);
#	endif
}

bool HasBackLighting()
{
#	if defined(EYE)
	return false;
#	else
	return HasLightingFlag(Permutation::LightingFlags::BackLighting);
#	endif
}

bool UseSkylightingShadowVisibility()
{
#	if defined(SKYLIGHTING_SHADOW_VIS)
#		if defined(TRUE_PBR)
	return PBR::IsFoliageMaterial(PBRFlags) && (PBRFlags & PBR::Flags::Subsurface) != 0;
#		else
	return HasLightingFlag(Permutation::LightingFlags::SoftLighting | Permutation::LightingFlags::RimLighting | Permutation::LightingFlags::BackLighting);
#		endif
#	else
	return false;
#	endif
}

#	if defined(SKYLIGHTING)
#		include "Skylighting/Skylighting.hlsli"
#	endif

#	if defined(SNOW_COVER)
#		undef SNOW
#		include "SnowCover/SnowCover.hlsli"
#	endif

#	if defined(WETNESS_EFFECTS)
bool IsActorRainSurface()
{
	return (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::IsCharacterRainSurface) != 0;
}

/** @brief Whether rain follows the model instead of the world, so it does not slide over animated meshes. */
bool IsWetnessAttachedToModel()
{
#		if defined(LANDSCAPE)
	return false;
#		else
	return (Permutation::VertexShaderDescriptor & Permutation::LightingFlags::Skinned) != 0 || IsActorRainSurface() || ((Permutation::VertexShaderDescriptor >> 24) & 0x3F) == Permutation::LightingTechnique::TreeAnim;
#		endif
}

/** @brief Whether splashes likely cover the rain flow, from a cheaper occlusion estimate than the lighting uses. */
bool IsWallRainHidden(float3 worldPosition, float3 vertexNormal, uint eyeIndex)
{
#		if defined(SKIN) || defined(HAIR)
	return false;
#		else
	// Actors get character rain spots in place of splashes.
	bool hidden = !IsActorRainSurface() && WetnessEffects::GetSplashCoverage(vertexNormal, 1.0) >= 1.0;
#			if defined(SKYLIGHTING)
	const float occlusionMargin = 0.25;
	[branch] if (hidden)
	{
		float occlusion = SphericalHarmonics::Unproject(Skylighting::SampleNoBias(worldPosition + (FrameBuffer::CameraPosAdjust[eyeIndex].xyz - FrameBuffer::CameraPosAdjust[0].xyz)), float3(0, 0, 1));
		hidden = occlusion >= WetnessEffects::SPLASH_OCCLUSION_CUTOFF + occlusionMargin;
	}
#			endif
	return hidden;
#		endif
}

/**
 * @brief Evaluates the surface rain flow, empty where it cannot show.
 *
 * Call it where few values are live: its registers add to the caller's for every pixel, raining or not.
 */
WetnessEffects::WallRainState EvaluateWallRain(PS_INPUT input, float3 vertexNormal, bool inWorld, float nearFactor, float2 parallaxOffset, uint eyeIndex)
{
	WetnessEffects::WallRainState rainFlow = (WetnessEffects::WallRainState)0;
	const bool attachToModel = IsWetnessAttachedToModel();
	// Derivatives are undefined next to pixels that skip the branch below, so take them before it.
	// Differentiate before adding the camera offset to preserve nearby detail far from the origin.
	float3 positionDx = ddx(input.WorldPosition.xyz);
	float3 positionDy = ddy(input.WorldPosition.xyz);
	float3 rainPositionDx = attachToModel ? ddx(input.ModelPosition.xyz) : positionDx;
	float3 rainPositionDy = attachToModel ? ddy(input.ModelPosition.xyz) : positionDy;
	[branch] if (WetnessEffects::GetWallRainFlowBlend(input.WorldPosition.xyz, vertexNormal, inWorld, nearFactor) > 0.0)
	{
		float3 rainPosition = attachToModel ? input.ModelPosition.xyz : input.WorldPosition.xyz + FrameBuffer::CameraPosAdjust[eyeIndex].xyz;
		rainPosition += rainPositionDx * parallaxOffset.x + rainPositionDy * parallaxOffset.y;
		[branch] if (!IsWallRainHidden(input.WorldPosition.xyz, vertexNormal, eyeIndex))
		{
			rainFlow = WetnessEffects::GetWallRainState(rainPosition, normalize(vertexNormal), positionDx, positionDy, rainPositionDx, rainPositionDy, attachToModel);
		}
	}
	return rainFlow;
}
#	endif

#	if defined(CS_HAIR_SHADING)
#		include "Hair/Hair.hlsli"
#	endif

#	if defined(LANDSCAPE)
#		include "Common/LightingLandscape.hlsli"
#	endif

#	if defined(TERRAIN_VARIATION) && !(defined(LOD) || defined(SKIN) || defined(HAIR) || defined(EYE) || defined(TREE_ANIM) || defined(LODOBJECTSHD) || defined(LODOBJECTS) || defined(DEPTH_WRITE_DECALS))
#		define TERRAIN_VARIATION_MESH
#	endif

#	if defined(TERRAIN_VARIATION) && (defined(LANDSCAPE) || defined(TERRAIN_VARIATION_MESH))
#		include "TerrainVariation/TerrainVariation.hlsli"
#	endif

#	if defined(EM_TERRAIN_VT_LAND) || defined(EM_LOD_TERRAIN) || defined(EM_TERRAIN_VT_OBJECTS) || (defined(EM_VT_BAKE) && defined(LANDSCAPE))
#		include "ExtendedMaterials/ExtendedMaterialsTerrainVT.hlsli"
#	endif
#	if defined(EM_TERRAIN_VT_OBJECTS)
#		include "ExtendedMaterials/ExtendedMaterialsLodTerrain.hlsli"
#	endif

#	if defined(EXTENDED_TRANSLUCENCY) && !(defined(LOD) || defined(SKIN) || defined(HAIR) || defined(EYE) || defined(TREE_ANIM) || defined(LODOBJECTSHD) || defined(LODOBJECTS) || defined(DEPTH_WRITE_DECALS))
#		include "ExtendedTranslucency/ExtendedTranslucency.hlsli"
#		define ANISOTROPIC_ALPHA
#	endif

#	if defined(CS_SKIN)
#		include "Skin/Skin.hlsli"
#	endif

#	if defined(PHYSICAL_SKY)
#		include "PhysicalSky/Common.hlsli"
#	endif

#	define LinearSampler SampColorSampler

#	include "Common/ShadowSampling.hlsli"
#	include "Common/WindowShadow.hlsli"

#	if defined(LIGHT_LIMIT_FIX)
#		include "LightLimitFix/LightLimitFix.hlsli"
#		if defined(NATIVE_LLF)
#			include "Common/NativeLightShadows.hlsli"
#		endif
#	endif

#	if defined(IBL)
#		include "IBL/IBL.hlsli"
#	endif

#	if defined(EXP_HEIGHT_FOG)
#		include "ExponentialHeightFog/ExponentialHeightFog.hlsli"
#	endif

#	if defined(PHYSICAL_SKY) || defined(EXP_HEIGHT_FOG)
#		include "Common/ViewMedium.hlsli"
#	endif

#	define SCENE_SUNLIGHT_HEADERS_INCLUDED
#	include "Common/SceneSunlight.hlsli"

#	include "Common/SceneAmbient.hlsli"

#	include "Common/LightingEval.hlsli"
#	if defined(CHARACTER_RAIN_SURFACE)
#		include "WetnessEffects/CharacterRainLighting.hlsli"
#	endif

#	if defined(EM_LOD_TERRAIN) && !defined(TRUE_PBR)
/// Sun lighting of LOD land under terrain virtual texture pages; pbrWeight is the share baked from TruePBR land.
void ApplyLodTerrainLighting(inout DirectLightingOutput lighting, DirectContext context, float3 pbrF0, float pbrRoughness, float ao, float pbrWeight)
{
	const float3 N = context.worldNormal;
	const float3 V = context.viewDir;
	// Vanilla Blinn-Phong has no N.L: on LOD land's broad normals a low sun lights wide areas of half-vector-aligned
	// texels it barely reaches, a fresnel-like glare that grows as the view steepens toward the sun.
	float legacyScale = saturate(dot(N, context.lightDir));
#		if defined(VANILLA_FRESNEL)
	if (SharedData::vanillaFresnelSettings.Enable && SharedData::vanillaFresnelSettings.EnableGGX)
		legacyScale = 1.0;  // its GGX lobe already has N.L
#		endif
	lighting.specular *= legacyScale;
	[branch] if (pbrWeight > 0.0)
	{
		// TruePBR land's sun lighting (PBR::GetDirectLightInput without glints, fuzz or thin surfaces).
		const float3 L = LightDisk::SpecularDirection(N, V, context.lightDir, context.lightDisk);
		const float3 H = normalize(V + L);
		const float NdotL = saturate(dot(N, L));
		const float NdotV = clamp(dot(N, V), EPSILON_DOT_CLAMP, 1.0);
		const float D = BRDF::D_GGX(pbrRoughness, saturate(dot(N, H))) * LightDisk::GGXNormalization(pbrRoughness, context.lightDisk);
		const float visibility = BRDF::Vis_SmithJoint(pbrRoughness, NdotV, max(NdotL, EPSILON_DOT_CLAMP));
		const float3 F = BRDF::F_Schlick(pbrF0, saturate(dot(V, H)));
		// Legacy light units, scaled as EvaluateWetnessLighting scales its PBR lobe in legacy shaders.
		const float3 pbrSpecular = D * visibility * F * context.lightColor * context.detailedShadow * NdotL * Color::PBRLightingCompensation * Color::PBRLightingScale;
		const float microShadow = SharedData::truePBRSettings.EnableMicroShadows != 0 ? lerp(1.0, ApproximateDirectOcculusion(ao, dot(N, context.lightDir)), SharedData::truePBRSettings.MicroShadowStrength) : 1.0;
		lighting.specular = lerp(lighting.specular, pbrSpecular * microShadow, pbrWeight);
		lighting.diffuse *= lerp(1.0, (1.0 - F) * microShadow, pbrWeight);
	}
}
#	endif

#	if defined(PHYSICAL_SKY) && !defined(DEFERRED)
float3 CompositeLightingAerialPerspective(float3 color, float3 worldPosition, float2 pixelPosition, float2 screenUV, bool inReflection)
{
	const float3 viewDir = normalize(worldPosition);
	const float2 skyCoord = PhysSky::SkyViewCoord(viewDir);
	if (inReflection && ViewAtmosphere::ReflectionEnabled() && (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::AdditiveLighting)) {
		const ViewAtmosphere::Medium medium = PhysSky::SampleReflectionMedium(viewDir, skyCoord, length(worldPosition), SampColorSampler, false);
		color = ColorManagement::SceneColor::ScaleByLinear(color, medium.transmittance);
	} else if (inReflection) {
		color = PhysSky::CompositeAerialPerspectiveReflection(color, viewDir, skyCoord, length(worldPosition), SampColorSampler);
	} else {
		color = PhysSky::CompositeAerialPerspective(color, skyCoord, pixelPosition, screenUV, length(worldPosition), SampColorSampler);
	}
	return color;
}
#	endif

#	if defined(FUR_SHELLS) && !defined(FUR_SHELLS_DEPTH)
#		define FUR_EARLY_DEPTH_STENCIL [earlydepthstencil]
#	else
#		define FUR_EARLY_DEPTH_STENCIL
#	endif

#	if defined(TRUE_PBR) || defined(PBR_MATO)
/// Vertex color for TintPBRMaterial: linear sRGB under Linear Lighting, else the working gamut.
float3 GetPBRVertexColor(float3 vertexColor)
{
	float3 linearColor = Color::CompensateConvertedColor(Color::SrgbToLinear(vertexColor));
	if (!ENABLE_LL)
		linearColor = Color::GamutTransform(linearColor);
	return PBR::ApplyVertexAOStrength(linearColor, SharedData::truePBRSettings.VertexAOStrength);
}

/// Tinted PBR material color as linear energy.
float3 TintPBRMaterial(float3 color, float3 vertexColor)
{
	return ENABLE_LL ? Color::ApplyLinearSrgbTint(color, vertexColor) : Color::SrgbToLinear(color) * vertexColor;
}
#	endif

#	if defined(PBR_MATO)
/// Projected diffuse in the PBR material domain, as Color::ProjectedDiffuse returns it under TRUE_PBR.
float3 GetProjectedPBRDiffuse(float3 color, float3 tint, float3 materialColorScale, bool linearInput)
{
	if (linearInput)
		color = Color::LinearToSrgb(color);
	color = max(0, color * tint * materialColorScale);
	return ENABLE_LL ? Color::GamutTransform(Color::CompensateConvertedColor(Color::SrgbToLinear(color))) : color;
}
#	endif

#	if defined(MULTI_LAYER_PARALLAX)
float3 BlendMultilayerParallax(float4 surface, float2 uv, float3 normalColor, float3 viewDirection, float3x3 tbn, float viewNormalAngle)
{
	static const float LayerThicknessToUV = 1.0 / 1024.0;

	float layerValue = MultiLayerParallaxData.x * TexLayerSampler.Sample(SampLayerSampler, uv).w;
	float3 tangentViewDirection = mul(viewDirection, tbn);
	float3 layerNormal = MultiLayerParallaxData.yyy * (normalColor.xyz * 2.0.xxx + float3(-1, -1, -2)) + float3(0, 0, 1);
	float layerViewAngle = dot(-tangentViewDirection.xyz, layerNormal.xyz) * 2;
	float3 layerViewProjection = -layerNormal.xyz * layerViewAngle.xxx - tangentViewDirection.xyz;
	float2 layerUv = uv * MultiLayerParallaxData.zw + (LayerThicknessToUV * (layerValue / abs(layerViewProjection.z))).xx * layerViewProjection.xy;
	float3 layerColor = Color::DiffuseToWorking(TexLayerSampler.Sample(SampLayerSampler, layerUv).xyz);
	return lerp(surface.rgb, layerColor, saturate(viewNormalAngle) * (1.0 - surface.a));
}
#	endif

#	if defined(LANDSCAPE) && defined(EMAT)
#		if defined(TRUE_PBR)
#			define LANDSCAPE_PARALLAX_ENABLED (SharedData::extendedMaterialSettings.EnableParallax)
#		else
#			if defined(RAYTRACED_ILLUMINATION) && defined(NATIVE_LLF) && defined(LIGHT_LIMIT_FIX) && defined(DEFERRED) && !defined(EM_VT_BAKE) && !defined(WORLD_MAP)
#				define NATIVE_LAND_RELIEF ((Permutation::ExtraFeatureDescriptor & kIlluminationPhysicalDraw) && DirectLighting::IsActive())
#			else
#				define NATIVE_LAND_RELIEF false
#			endif
#			define LANDSCAPE_PARALLAX_ENABLED                                                        \
				(!NATIVE_LAND_RELIEF && (SharedData::extendedMaterialSettings.EnableTerrainParallax || \
					(SharedData::extendedMaterialSettings.EnableParallax && ((Permutation::ExtraFeatureDescriptor & Permutation::ExtraFeatureFlags::THLandHasDisplacement) != 0))))
#		endif
#	endif

#	if defined(LANDSCAPE)
#		if defined(TERRAIN_VARIATION) || defined(EMAT)
#			define LANDSCAPE_OFFSET_PARAM , StochasticOffsets sharedOffset
#			define LANDSCAPE_OFFSET_ARG , sharedOffset
#		else
#			define LANDSCAPE_OFFSET_PARAM
#			define LANDSCAPE_OFFSET_ARG
#		endif

/// The landscape layer blend of one pixel, in the form the shading below consumes it.
struct LandscapeBlend
{
	float3 rgb;  // blended diffuse in working space, before Color::Albedo
	float alpha;
	float3 normalRGB;  // blended normal map sample (TruePBR layers reconstructed to three channels)
	float normalAlpha;
	float4 rmaos;  // TruePBR roughness, metallic, AO, specular level
	float4 glint;
};

#		if !defined(EM_TERRAIN_VT_LAND)
/// Blends the six landscape layers (and the seams' borrowed ones) at `uv` with the weights in `input`.
LandscapeBlend BlendLandscapeLayers(PS_INPUT input, float2 uv, bool landscapeSeams LANDSCAPE_OFFSET_PARAM)
{
	float3 blendedRGB = 0;
	float blendedAlpha = 0;
	float3 blendedNormalRGB = 0;
	float blendedNormalAlpha = 0;
	float4 glintParameters = 0;
#			if defined(TRUE_PBR)
	float4 blendedRMAOS = 0;
#			endif

#			if defined(TERRAIN_VARIATION)
#				define SampleTerrain(TEX, SAMP, UV, OFFSET) StochasticEffectBias(TEX, SAMP, UV, OFFSET, SharedData::MipBias)
#				define SampleTerrainColor(TEX, SAMP, UV, OFFSET, PBR) StochasticEffectBias(TEX, SAMP, UV, OFFSET, SharedData::MipBias, true, PBR)
#			else
#				define SampleTerrain(TEX, SAMP, UV, OFFSET) TEX.SampleBias(SAMP, UV, SharedData::MipBias)
#				define SampleTerrainColor(TEX, SAMP, UV, OFFSET, PBR) Color::DiffuseToWorking(TEX.SampleBias(SAMP, UV, SharedData::MipBias), PBR)
#			endif
#			if defined(TRUE_PBR)
	LIGHTING_LANDSCAPE_BLEND_ONE_LAYER_PBR(0, TexColorSampler, SampColorSampler, TexNormalSampler, SampNormalSampler, TexRMAOSSampler, SampRMAOSSampler, PBRParams1, LandscapeTexture1GlintParameters, input.LandBlendWeights1.x)
	LIGHTING_LANDSCAPE_BLEND_ONE_LAYER_PBR(1, TexLandColor2Sampler, SampLandColor2Sampler, TexLandNormal2Sampler, SampLandNormal2Sampler, TexLandRMAOS2Sampler, SampLandRMAOS2Sampler, LandscapeTexture2PBRParams, LandscapeTexture2GlintParameters, input.LandBlendWeights1.y)
	LIGHTING_LANDSCAPE_BLEND_ONE_LAYER_PBR(2, TexLandColor3Sampler, SampLandColor3Sampler, TexLandNormal3Sampler, SampLandNormal3Sampler, TexLandRMAOS3Sampler, SampLandRMAOS3Sampler, LandscapeTexture3PBRParams, LandscapeTexture3GlintParameters, input.LandBlendWeights1.z)
	LIGHTING_LANDSCAPE_BLEND_ONE_LAYER_PBR(3, TexLandColor4Sampler, SampLandColor4Sampler, TexLandNormal4Sampler, SampLandNormal4Sampler, TexLandRMAOS4Sampler, SampLandRMAOS4Sampler, LandscapeTexture4PBRParams, LandscapeTexture4GlintParameters, input.LandBlendWeights1.w)
	LIGHTING_LANDSCAPE_BLEND_ONE_LAYER_PBR(4, TexLandColor5Sampler, SampLandColor5Sampler, TexLandNormal5Sampler, SampLandNormal5Sampler, TexLandRMAOS5Sampler, SampLandRMAOS5Sampler, LandscapeTexture5PBRParams, LandscapeTexture5GlintParameters, input.LandBlendWeights2.x)
	LIGHTING_LANDSCAPE_BLEND_ONE_LAYER_PBR(5, TexLandColor6Sampler, SampLandColor6Sampler, TexLandNormal6Sampler, SampLandNormal6Sampler, TexLandRMAOS6Sampler, SampLandRMAOS6Sampler, LandscapeTexture6PBRParams, LandscapeTexture6GlintParameters, input.LandBlendWeights2.y)
#			else
	LIGHTING_LANDSCAPE_BLEND_ONE_LAYER(0, TexColorSampler, SampColorSampler, TexNormalSampler, SampNormalSampler, input.LandBlendWeights1.x)
	LIGHTING_LANDSCAPE_BLEND_ONE_LAYER(1, TexLandColor2Sampler, SampLandColor2Sampler, TexLandNormal2Sampler, SampLandNormal2Sampler, input.LandBlendWeights1.y)
	LIGHTING_LANDSCAPE_BLEND_ONE_LAYER(2, TexLandColor3Sampler, SampLandColor3Sampler, TexLandNormal3Sampler, SampLandNormal3Sampler, input.LandBlendWeights1.z)
	LIGHTING_LANDSCAPE_BLEND_ONE_LAYER(3, TexLandColor4Sampler, SampLandColor4Sampler, TexLandNormal4Sampler, SampLandNormal4Sampler, input.LandBlendWeights1.w)
	LIGHTING_LANDSCAPE_BLEND_ONE_LAYER(4, TexLandColor5Sampler, SampLandColor5Sampler, TexLandNormal5Sampler, SampLandNormal5Sampler, input.LandBlendWeights2.x)
	LIGHTING_LANDSCAPE_BLEND_ONE_LAYER(5, TexLandColor6Sampler, SampLandColor6Sampler, TexLandNormal6Sampler, SampLandNormal6Sampler, input.LandBlendWeights2.y)
#			endif
	// clang-format off
	[branch] if (landscapeSeams)
	{
		LANDSCAPE_SEAMS_BLEND_EXTRAS
	}
	// clang-format on
#			undef SampleTerrain
#			undef SampleTerrainColor

	LandscapeBlend result;
	result.rgb = blendedRGB;
	result.alpha = blendedAlpha;
	result.normalRGB = blendedNormalRGB;
	result.normalAlpha = blendedNormalAlpha;
#			if defined(TRUE_PBR)
	result.rmaos = blendedRMAOS;
#			else
	result.rmaos = 0;
#			endif
	result.glint = glintParameters;
	return result;
}
#		endif  // !EM_TERRAIN_VT_LAND
#	endif      // LANDSCAPE

#	if defined(LANDSCAPE) && defined(EMAT)
/// Height-sharpened landscape layer weights at `coords` (sum 1), from the layers of `input`, and
/// the raw blended height there at HeightScale 1 (TruePBR layer scales kept) and full height blending:
/// what the terrain virtual texture's height layer stores and what GetParallaxCoords blends near the camera.
/// @param mipLevels Shared mip of the layers (ExtendedMaterials::InitializeTerrainMipLevels).
float LandscapeHeightWeights(PS_INPUT input, float2 coords, float mipLevels[EM_TERRAIN_LAYERS], StochasticOffsets sharedOffset, out float weights[EM_TERRAIN_LAYERS])
{
	float4 w1 = input.LandBlendWeights1;
	EM_TERRAIN_WEIGHTS2 w2 = input.LandBlendWeights2.EM_TERRAIN_WEIGHTS2_SWIZZLE;
	const float totalWeight = dot(w1, 1.0) + dot(w2, 1.0);
	if (totalWeight > 0.0) {
		w1 /= totalWeight;
		w2 /= totalWeight;
	}

	DisplacementParams params[EM_TERRAIN_LAYERS];
	[unroll] for (uint i = 0; i < EM_TERRAIN_LAYERS; i++)
	{
		params[i].DisplacementScale = 1.0;
		params[i].DisplacementOffset = 0.0;
		params[i].HeightScale = 1.0;
		params[i].FlattenAmount = 0.0;
	}
#		if defined(TRUE_PBR)
	params[0].HeightScale = PBRParams1.y;
	params[1].HeightScale = LandscapeTexture2PBRParams.y;
	params[2].HeightScale = LandscapeTexture3PBRParams.y;
	params[3].HeightScale = LandscapeTexture4PBRParams.y;
	params[4].HeightScale = LandscapeTexture5PBRParams.y;
	params[5].HeightScale = LandscapeTexture6PBRParams.y;
#			if defined(EM_VT_BAKE)
	if (LandscapeSeams::IsActive()) {
		params[6].HeightScale = LandscapeSeams::Data.PBRParams[0].y;
		params[7].HeightScale = LandscapeSeams::Data.PBRParams[1].y;
	}
#			endif
#		endif

	const float blendFactor = SharedData::extendedMaterialSettings.EnableHeightBlending ? 1.0 : 0.0;
	w1 = lerp(w1, smoothstep(0, 1, w1), blendFactor);
	w2 = lerp(w2, smoothstep(0, 1, w2), blendFactor);
	const ExtendedMaterials::TerrainHeightBlend blend = ExtendedMaterials::PrepareTerrainHeightBlend(blendFactor, w1, w2, params);
	return ExtendedMaterials::GetTerrainHeightPrepared(0.0, input, coords, mipLevels, params, blend, w1, w2, sharedOffset, weights);
}
#	endif

#	if defined(LANDSCAPE) && defined(EMAT) && defined(EM_VT_BAKE)
struct VTBakeOutput
{
	float4 Albedo: SV_Target0;
	float4 Normal: SV_Target1;
	float4 Rmaos: SV_Target2;
	float4 Height: SV_Target3;
};

/// Extended Materials terrain virtual texture bake (ExtendedMaterials TerrainVT, entry point compiled
/// with EM_VT_BAKE): the landscape material of the page texel with the same layer blend, Terrain
/// Variation, height blend and landscape seams as shading uses, stored as TerrainVT documents:
/// albedo (TerrainVT::EncodeAlbedo), tangent-space normal xy * 0.5 + 0.5 with specular power (TerrainVT::EncodeSpecPower) and gloss,
/// TruePBR RMAOS, and the raw blended height the parallax trace reads (TerrainVT::EncodeHeight).
/// Albedo carries the vertex tint (colour over its brightest channel), as the LOD background and the LOD
/// diffuse do; shading keeps only the vertex brightness where the page shows.
VTBakeOutput TerrainVTBakePS(PS_INPUT input)
{
	const bool landscapeSeams = LandscapeSeams::IsActive();
	[branch] if (landscapeSeams)
	{
		LandscapeSeams::Load(input.WorldPosition.xy + FrameBuffer::CameraPosAdjust[0].xy, input.LandBlendWeights1, input.LandBlendWeights2);
	}

	// The borrowed layers' weights ride in zw (EM_TERRAIN_LAYERS); zero without seams.
	input.LandBlendWeights2.zw = LandscapeSeams::ExtraWeights;
	const float totalWeight = dot(input.LandBlendWeights1, 1.0) + dot(input.LandBlendWeights2, 1.0);
	if (totalWeight > 0.0) {
		input.LandBlendWeights1 /= totalWeight;
		input.LandBlendWeights2 /= totalWeight;
	}

	const float2 uv = input.TexCoord0.xy;
	float mipLevels[EM_TERRAIN_LAYERS];
	float maxTexDim;
	ExtendedMaterials::InitializeTerrainMipLevels(uv, mipLevels, maxTexDim);
#		if defined(TERRAIN_VARIATION)
	StochasticOffsets sharedOffset = ComputeStochasticOffsets(input.WorldPosition.xy + FrameBuffer::CameraPosAdjust[0].xy, input.Position.xy);
#		else
	StochasticOffsets sharedOffset = (StochasticOffsets)0;
#		endif

	float height = 0.0;
	[branch] if (LANDSCAPE_PARALLAX_ENABLED)
	{
		float weights[EM_TERRAIN_LAYERS];
		height = LandscapeHeightWeights(input, uv, mipLevels, sharedOffset, weights);
		if (SharedData::extendedMaterialSettings.EnableHeightBlending) {
			input.LandBlendWeights1 = float4(weights[0], weights[1], weights[2], weights[3]);
			input.LandBlendWeights2 = float4(weights[4], weights[5], weights[6], weights[7]);
		}
	}
	LandscapeSeams::ExtraWeights = input.LandBlendWeights2.zw;

	const LandscapeBlend blend = BlendLandscapeLayers(input, uv, landscapeSeams LANDSCAPE_OFFSET_ARG);

	float3 albedo = blend.rgb;
	if (!SharedData::lodBlendingSettings.DisableTerrainVertexColors)
		albedo *= ColorManagement::SRGBToWorking(input.Color.rgb / max(max(max(input.Color.r, input.Color.g), input.Color.b), EPSILON_DIVISION));

	VTBakeOutput output;
	output.Albedo = float4(TerrainVT::EncodeAlbedo(albedo), 1.0);
	output.Height = TerrainVT::EncodeHeight(height);
	// Toksvig: the blended normal-map mip shortens with the normal spread a page texel averages, so coarse
	// (distant) pages widen their highlight by it instead of sparkling.
	const float normalLength = clamp(length(blend.normalRGB * 2.0 - 1.0), 0.05, 1.0);
#		if defined(TRUE_PBR)
	float4 rmaos = saturate(blend.rmaos);
	const float alpha = rmaos.x * rmaos.x;
	rmaos.x = sqrt(sqrt(alpha * alpha + rcp(normalLength) - 1.0));
	output.Normal = float4(blend.normalRGB.xy, 0.0, saturate(blend.normalAlpha));
	output.Rmaos = saturate(rmaos);
#		else
	float specPower = dot(input.LandBlendWeights1, LandscapeTexture1to4IsSpecPower) + dot(input.LandBlendWeights2.xy, LandscapeTexture5to6IsSpecPower.xy);
	if (landscapeSeams)
		specPower += dot(LandscapeSeams::ExtraWeights, LandscapeSeams::Data.SpecPower);
	const float toksvig = normalLength / lerp(specPower, 1.0, normalLength);
	const float gloss = saturate(blend.normalAlpha) * (1.0 + toksvig * specPower) / (1.0 + specPower);
	output.Normal = float4(blend.normalRGB.xy, TerrainVT::EncodeSpecPower(toksvig * specPower), gloss);
	output.Rmaos = float4(1.0, 0.0, 1.0, 0.04);
#		endif
	return output;
}
#	endif

FUR_EARLY_DEPTH_STENCIL PS_OUTPUT main(PS_INPUT input,
#	ifdef SSPP_ACTOR_COATINGS
	uint primitive : SV_PrimitiveID,
#	endif
	bool frontFace : SV_IsFrontFace)
{
	PS_OUTPUT psout;
#	if defined(SNOW_COVER)
	bool snowActive = SnowCover::IsActive() && !(Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::SnowInactive);
#		if defined(TREE_ANIM)
	const bool applySnow = snowActive;
#		else
	const bool applySnow = snowActive && !(Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::NoSnow);
#		endif
#	endif
#	if defined(LANDSCAPE) && defined(SNOW_DEFORMATION)
	const float groundCompaction = input.WorldPosition.w;
	const float authoredSnowCompaction = input.PreviousWorldPosition.w;
	const float snowBlanketBlend = SDDecodeBurialInterpolants(input.ModelPosition.zw);
	const float snowBurial = saturate(snowBlanketBlend);
	input.WorldPosition.w = 1.0;
	input.PreviousWorldPosition.w = 1.0;
#	endif
	uint eyeIndex = Stereo::GetEyeIndexPS(input.Position, VPOSOffset);

	float3 viewPosition = mul(FrameBuffer::CameraView[eyeIndex], float4(input.WorldPosition.xyz, 1)).xyz;
	float3 viewDirection = -normalize(input.WorldPosition.xyz);
#	if defined(ILLUMINATION_SHORE_MESH)
	if (Permutation::ExtraFeatureDescriptor & kIlluminationShoreWave)
		discard;
#	endif
#	if defined(TRUE_PBR)
	const bool isFoliage = PBR::IsFoliageMaterial(PBRFlags);
	const bool isThinSurface = PBR::IsThinSurfaceMaterial(PBRFlags);
#		if defined(TREE_ANIM)
	const bool foliageNormals = true;
#		else
	const bool foliageNormals = isFoliage;
#		endif
	const bool thinSurfaceNormals = foliageNormals || isThinSurface;
	float3 thinSurfaceFaceNormal = PBR::GetThinSurfaceFaceNormal(input.WorldPosition.xyz, viewDirection, float3(0, 0, 1));
#	endif

	float2 screenUV = FrameBuffer::ViewToUV(viewPosition, true, eyeIndex);
	float screenNoise = Random::InterleavedGradientNoise(Stereo::EyeStableNoiseCoord(input.Position.xy, SharedData::BufferDim.xy), SharedData::FrameCount);

#	if defined(DEFERRED)
	const bool inWorld = true;
#	else
	const bool inWorld = (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::InWorld);
#	endif
	const bool inReflection = Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::InReflection;

	float nearFactor = smoothstep(4096.0 * 2.5, 0.0, viewPosition.z);

#	if defined(SKINNED) || !defined(MODELSPACENORMALS)
	float3x3 tbn = float3x3(input.TBN0.xyz, input.TBN1.xyz, input.TBN2.xyz);

#		if !defined(TREE_ANIM) && !defined(LOD)
	// Fix incorrect vertex normals on double-sided meshes
#			if defined(TRUE_PBR) && defined(FUR_SHELLS)
	if (!frontFace && !isThinSurface && input.FurShell <= 0.0)
#			elif defined(TRUE_PBR)
	if (!frontFace && !isThinSurface)
#			elif defined(FUR_SHELLS)
	if (!frontFace && input.FurShell <= 0.0)
#			else
	if (!frontFace)
#			endif
		tbn = lerp(tbn, -tbn, nearFactor);
#		endif

	float3x3 tbnTr = transpose(tbn);

	tbnTr[0] = normalize(tbnTr[0]);
	tbnTr[1] = normalize(tbnTr[1]);
	tbnTr[2] = normalize(tbnTr[2]);

#		if defined(TRUE_PBR)
	// Winding is constant per triangle, so this cannot split bent normals mid-surface like a per-pixel flip.
	if (thinSurfaceNormals && !frontFace)
		tbnTr = -tbnTr;
#		endif

	tbn = transpose(tbnTr);

#	endif  // defined (SKINNED) || !defined (MODELSPACENORMALS)

#	if defined(LANDSCAPE)
	const bool landscapeSeams = LandscapeSeams::IsActive();
	[branch] if (landscapeSeams)
	{
		LandscapeSeams::Load(input.WorldPosition.xy + FrameBuffer::CameraPosAdjust[eyeIndex].xy, input.LandBlendWeights1, input.LandBlendWeights2);
	}
#	endif

#	if !defined(TRUE_PBR)
#		if defined(LANDSCAPE)
	float shininess = dot(input.LandBlendWeights1, LandscapeTexture1to4IsSpecPower) + input.LandBlendWeights2.x * LandscapeTexture5to6IsSpecPower.x + input.LandBlendWeights2.y * LandscapeTexture5to6IsSpecPower.y;
	if (landscapeSeams)
		shininess += dot(LandscapeSeams::ExtraWeights, LandscapeSeams::Data.SpecPower);
#		elif defined(EM_LOD_TERRAIN)
	// LOD land draws set no material constants (they hold the previous draw's); the page supplies the power.
	float shininess = 0.0;
#		else
	float shininess = HasSpecular() ? SpecularColor.w : 0.0;
#		endif  // defined (LANDSCAPE)
#	endif

#	if defined(TERRAIN_BLENDING)
	float blendFactorTerrain = 0.0;
	[flatten] if (SharedData::terrainBlendingSettings.Enabled)
	{
		float depthSampled = TerrainBlending::TerrainBlendingMaskTexture[input.Position.xy].x;

		float depthSampledLinear = SharedData::GetScreenDepth(depthSampled);
		float depthPixelLinear = SharedData::GetScreenDepth(input.Position.z);

		blendFactorTerrain = saturate((depthSampledLinear - depthPixelLinear) / 5.0);

		if (input.Position.z == depthSampled)
			blendFactorTerrain = 1;
	}
#	endif

	float2 uv = input.TexCoord0.xy;
	float2 uvOriginal = uv;
	float2 uvOriginal_ddx = ddx(uvOriginal);
	float2 uvOriginal_ddy = ddy(uvOriginal);

#	if defined(FUR_SHELLS)
	const float furMipScale = exp2(SharedData::MipBias);
	float4 furSample = FurShells::TexShell.SampleGrad(SampColorSampler, FurShells::GetClumpedUv(uv, input.FurShell, GetFurWet()), ddx(uv) * furMipScale, ddy(uv) * furMipScale);
	bool furRootCovered = FurShells::IsRootCovered(input.FurRoot, eyeIndex);
#		if defined(MODELSPACENORMALS)
	float3 furFacingNormal = cross(ddx(input.WorldPosition.xyz), ddy(input.WorldPosition.xyz));
#		else
	float3 furFacingNormal = tbnTr[2];
#		endif
	float furFacing = abs(dot(furFacingNormal, viewDirection)) * rsqrt(max(dot(furFacingNormal, furFacingNormal), 1e-12));
	float furCoverage = FurShells::GetCoverage(furSample, lerp(FurShells::RootThreshold, FurShells::TipThreshold, input.FurShell), uv) * FurShells::GetLayerWeight(input.FurShell);
	if (input.FurShell > 0.0 && (furRootCovered || furCoverage < screenNoise))
		discard;
#	endif

#	if defined(TRUE_PBR)
	const bool pbrTextures = true;
#	elif defined(RAYTRACED_ILLUMINATION) && !defined(WORLD_MAP)
	const bool pbrTextures = (Permutation::ExtraFeatureDescriptor & kIlluminationPhysicalDraw) != 0;
#	else
	const bool pbrTextures = false;
#	endif

	// Lattice cell comes from the geometric UV, before the parallax block below rewrites uv.
#	if !defined(LANDSCAPE) && (defined(TERRAIN_VARIATION_MESH) || defined(EMAT))
	StochasticOffsets meshOffset = (StochasticOffsets)0;
#		if defined(TERRAIN_VARIATION_MESH)
	const bool applyMeshTV = (Permutation::ExtraFeatureDescriptor & Permutation::ExtraFeatureFlags::TVMeshVariation) != 0;
	[branch] if (applyMeshTV)
	{
		meshOffset = ComputeStochasticOffsetsMesh(uvOriginal, input.Position.xy);
	}
#		else
	const bool applyMeshTV = false;
#		endif
#	endif

#	if defined(TERRAIN_VARIATION_MESH) && !defined(LANDSCAPE)
#		define MESH_TV_SAMPLE(DEST, TEX, SAMP, UV)                     \
			{                                                           \
				[branch] if (applyMeshTV)                               \
				{                                                       \
					DEST = StochasticEffect(TEX, SAMP, UV, meshOffset); \
				}                                                       \
				else                                                    \
				{                                                       \
					DEST = TEX.Sample(SAMP, UV);                        \
				}                                                       \
			}
#		define MESH_TV_SAMPLE_BIAS(DEST, TEX, SAMP, UV, COLOR)                                                      \
			{                                                                                                        \
				[branch] if (applyMeshTV)                                                                            \
				{                                                                                                    \
					DEST = StochasticEffectBias(TEX, SAMP, UV, meshOffset, SharedData::MipBias, COLOR, pbrTextures); \
				}                                                                                                    \
				else                                                                                                 \
				{                                                                                                    \
					DEST = TEX.SampleBias(SAMP, UV, SharedData::MipBias);                                            \
					if (COLOR)                                                                                       \
						DEST = Color::DiffuseToWorking(DEST, pbrTextures);                                           \
				}                                                                                                    \
			}
#		define MESH_TV_HEIGHT(DEST, TEX, SAMP, UV, MIP, CHANNEL)                            \
			{                                                                                \
				[branch] if (applyMeshTV)                                                    \
				{                                                                            \
					DEST = StochasticHeightChannel(TEX, SAMP, UV, MIP, CHANNEL, meshOffset); \
				}                                                                            \
				else                                                                         \
				{                                                                            \
					DEST = TEX.SampleLevel(SAMP, UV, MIP)[CHANNEL];                          \
				}                                                                            \
			}
#	else
#		define MESH_TV_SAMPLE(DEST, TEX, SAMP, UV) DEST = TEX.Sample(SAMP, UV)
#		define MESH_TV_SAMPLE_BIAS(DEST, TEX, SAMP, UV, COLOR)        \
			{                                                          \
				DEST = TEX.SampleBias(SAMP, UV, SharedData::MipBias);  \
				if (COLOR)                                             \
					DEST = Color::DiffuseToWorking(DEST, pbrTextures); \
			}
#		define MESH_TV_HEIGHT(DEST, TEX, SAMP, UV, MIP, CHANNEL) DEST = TEX.SampleLevel(SAMP, UV, MIP)[CHANNEL]
#	endif

#	if defined(RAYTRACED_ILLUMINATION) && defined(NATIVE_LLF) && defined(LIGHT_LIMIT_FIX) && defined(DEFERRED) && defined(EMAT) && !defined(LANDSCAPE) && !defined(TRUE_PBR) && !defined(WORLD_MAP)
	const bool nativeExtended = (Permutation::ExtraFeatureDescriptor & kIlluminationExtendedDraw) && DirectLighting::IsActive();
#	else
	const bool nativeExtended = false;
#	endif

#	if defined(EMAT)
	// Over the last quarter of ParallaxCheapDistance the shadow trace steps down to far quality one iteration at a time,
	// and terrain point-light parallax shadows (hasTerrainParallaxShadow, cut at that distance) fade out.
	const float parallaxFarFade = smoothstep(0.75 * ExtendedMaterials::ParallaxCheapDistance, ExtendedMaterials::ParallaxCheapDistance, viewPosition.z);
	float parallaxShadowQuality = lerp(ExtendedMaterials::ParallaxNearShadowQuality, ExtendedMaterials::ParallaxFarShadowQuality, parallaxFarFade);
	float terrainDirectionalShadowQuality = parallaxShadowQuality;
#		define COMPUTE_TERRAIN_SHADOW_BASE(OUT_SH0) ExtendedMaterials::ComputeTerrainParallaxShadowBaseHeight(input, uv, mipLevels, terrainDirectionalShadowQuality, screenNoise, displacementParams, sharedOffset, OUT_SH0)
#		define EVAL_TERRAIN_DIR_SHADOW(BASE_SH0, DIR_TS) ExtendedMaterials::EvaluateTerrainDirectionalParallaxShadowMultiplier(input, uv, mipLevels, DIR_TS, terrainDirectionalShadowQuality, screenNoise, displacementParams, sharedOffset, BASE_SH0)
#	endif

#	if defined(LANDSCAPE)
#		if defined(TERRAIN_VARIATION) || defined(EMAT)
#			if defined(TERRAIN_VARIATION)
	StochasticOffsets sharedOffset = ComputeStochasticOffsets(input.WorldPosition.xy + FrameBuffer::CameraPosAdjust[eyeIndex].xy, input.Position.xy);
#			else
	StochasticOffsets sharedOffset = (StochasticOffsets)0;
#			endif
#		endif
#		if defined(EMAT)
	float mipLevels[EM_TERRAIN_LAYERS];
	bool hasTerrainParallaxShadow = false;
#		endif
#	else
	float mipLevel = 0;
#	endif  // LANDSCAPE
	float sh0 = 0;
#	if defined(SNOW_COVER) && defined(EMAT)
	bool snowHeightSampled = false;
#	endif
	float2 parallaxSurfaceHeight = float2(0.5, 0.0);

#	if defined(EMAT)
#		if defined(LANDSCAPE)
	DisplacementParams displacementParams[EM_TERRAIN_LAYERS];
	displacementParams[0].DisplacementScale = 1.f;
	displacementParams[0].DisplacementOffset = 0.f;
	displacementParams[0].HeightScale = 1;
	displacementParams[0].FlattenAmount = 0;
#		else
	DisplacementParams displacementParams;
	displacementParams.DisplacementScale = 1.f;
	displacementParams.DisplacementOffset = 0.f;
	displacementParams.HeightScale = 1;
	displacementParams.FlattenAmount = 0;
#		endif

#	endif

	float curvature = 0;
	float normalSmoothness = 0;

#	if !defined(MODELSPACENORMALS)
	float3 vertexNormal = tbnTr[2];
#		if defined(EMAT)

	if (SharedData::extendedMaterialSettings.EnableParallaxWarpingFix
#			if defined(LANDSCAPE)
	    && LANDSCAPE_PARALLAX_ENABLED
#			endif
	) {
		float3 ndx = ddx(vertexNormal);
		float3 ndy = ddy(vertexNormal);
		float3 fdx = ddx(input.WorldPosition.xyz);
		float3 fdy = ddy(input.WorldPosition.xyz);
		float fragSize = rcp(length(max(abs(fdx), abs(fdy))));
		float normalDelta = length(max(abs(ndx), abs(ndy))) * fragSize;
		float3 flatWorldNormal = normalize(-cross(fdx, fdy));
		normalSmoothness = saturate(1.0 - dot(vertexNormal, flatWorldNormal));
#			if defined(LANDSCAPE)
		curvature = sqrt(normalDelta);
		displacementParams[0].HeightScale = saturate(1.0 - curvature);
		displacementParams[0].FlattenAmount = (normalSmoothness + curvature);
#			else
		// Objects: do not crush HeightScale (that flattens convex faces you are looking at).
		// Only add FlattenAmount past the facing hemisphere (grazing > facing) and only if bent.
		// Flat walls stay at bend ≈ 0. Flatten tracks UV stretch (÷ facing).
		curvature = normalDelta;
		float facing = saturate(dot(vertexNormal, viewDirection));
		float grazing = 1.0 - facing;
		float bend = saturate(normalSmoothness + curvature);
		float silhouette = saturate(grazing - facing);
		// Cap FlattenAmount: ÷facing tracks UV stretch but can explode at grazing (~14× at the 0.0625 floor).
		displacementParams.FlattenAmount = saturate(silhouette * bend * rcp(max(facing, 0.0625)));
#			endif
	}
#		endif
#	endif

	float3 entryNormal = 0;
	float3 entryNormalTS = 0;
	float eta = 1;
	float3 refractedViewDirection = viewDirection;
	float4 sampledCoatColor = PBRParams2;
	float3 complexSpecular = 1.0;  // Declare complexSpecular at a higher scope so it's available throughout the shader (NEEDED FOR STOCH. FIX)

#	if defined(EMAT)
#		if defined(PARALLAX) && (defined(SKINNED) || !defined(MODELSPACENORMALS))
	if (!nativeExtended && SharedData::extendedMaterialSettings.EnableParallax) {
		mipLevel = ExtendedMaterials::GetMipLevel(uv, TexParallaxSampler);
		uv = ExtendedMaterials::GetParallaxCoords(viewPosition.z, uv, mipLevel, viewDirection, tbnTr, screenNoise, TexParallaxSampler, SampParallaxSampler, 0, ExtendedMaterials::HeightSourceMeshParallax, displacementParams, applyMeshTV, meshOffset, parallaxSurfaceHeight);
		if (SharedData::extendedMaterialSettings.EnableShadows && parallaxShadowQuality > 0.0) {
			MESH_TV_HEIGHT(sh0, TexParallaxSampler, SampParallaxSampler, uv, mipLevel, 0);
#			if defined(SNOW_COVER)
			snowHeightSampled = true;
#			endif
		}
	}
#		endif  // defined(PARALLAX) && (defined(SKINNED) || !defined(MODELSPACENORMALS))

	bool complexMaterial = false;
	bool complexMaterialParallax = false;
	float4 complexMaterialColor = 1.0;

#		if defined(ENVMAP) || defined(MULTI_LAYER_PARALLAX) || defined(EYE)
	float4 envMaskSample;
	MESH_TV_SAMPLE(envMaskSample, TexEnvMaskSampler, SampEnvMaskSampler, uv);
	float envMaskBase = envMaskSample.x;
	if (!nativeExtended && SharedData::extendedMaterialSettings.EnableComplexMaterial) {
		const float kMaskEpsilon = (4.0 / 255.0);

		const float4 mipSample = TexEnvMaskSampler.SampleLevel(SampEnvMaskSampler, uv, 15);
		complexMaterial = mipSample.w < (1.0 - kMaskEpsilon);

		const bool grayscaleMask = (abs(mipSample.x - mipSample.y) < kMaskEpsilon) &&
		                           (abs(mipSample.x - mipSample.z) < kMaskEpsilon) &&
		                           (abs(mipSample.y - mipSample.z) < kMaskEpsilon);
		// Preserve height-only masks while rejecting grayscale environment masks
		const bool solidBlackHeightMask = all(mipSample.xyz < kMaskEpsilon) &&
		                                  mipSample.w > kMaskEpsilon &&
		                                  mipSample.w < (1.0 - kMaskEpsilon);
		if (grayscaleMask && !solidBlackHeightMask)
			complexMaterial = false;

		if (complexMaterial) {
			if (envMaskSample.w > kMaskEpsilon && envMaskSample.w < (1.0 - kMaskEpsilon)) {
				complexMaterialParallax = true;
				mipLevel = ExtendedMaterials::GetMipLevel(uv, TexEnvMaskSampler);
				uv = ExtendedMaterials::GetParallaxCoords(viewPosition.z, uv, mipLevel, viewDirection, tbnTr, screenNoise, TexEnvMaskSampler, SampTerrainParallaxSampler, 3, ExtendedMaterials::HeightSourceMeshEnvMask, displacementParams, applyMeshTV, meshOffset, parallaxSurfaceHeight);
				if (SharedData::extendedMaterialSettings.EnableShadows && parallaxShadowQuality > 0.0) {
					MESH_TV_HEIGHT(sh0, TexEnvMaskSampler, SampEnvMaskSampler, uv, mipLevel, 3);
#			if defined(SNOW_COVER)
					snowHeightSampled = true;
#			endif
				}
				MESH_TV_SAMPLE(complexMaterialColor, TexEnvMaskSampler, SampEnvMaskSampler, uv);
			} else {
				complexMaterialColor = envMaskSample;
			}
			envMaskBase = complexMaterialColor.x;
		}
	}
#		endif  // ENVMAP

#		if defined(TRUE_PBR) && !defined(LANDSCAPE) && !defined(LODLANDSCAPE)
	bool PBRParallax = false;
	[branch] if ((PBRFlags & PBR::Flags::HasFeatureTexture0) != 0)
	{
		float4 sampledCoatProperties;
		MESH_TV_SAMPLE(sampledCoatProperties, TexRimSoftLightWorldMapOverlaySampler, SampRimSoftLightWorldMapOverlaySampler, uv);
		sampledCoatColor.rgb *= Color::Diffuse(sampledCoatProperties.rgb);
		sampledCoatColor.a *= sampledCoatProperties.a;
	}
#			if !defined(FACEGEN) && (defined(SKINNED) || !defined(MODELSPACENORMALS))
	[branch] if (SharedData::extendedMaterialSettings.EnableParallax && (PBRFlags & PBR::Flags::HasDisplacement) != 0)
	{
		PBRParallax = true;
		[branch] if ((PBRFlags & PBR::Flags::InterlayerParallax) != 0)
		{
			displacementParams.HeightScale *= PBRParams1.y;
			displacementParams.DisplacementScale = 0.5;
			displacementParams.DisplacementOffset = -0.25;

			eta = lerp(1.0, (1 - sqrt(MultiLayerParallaxData.y)) / (1 + sqrt(MultiLayerParallaxData.y)), sampledCoatColor.w);
			[branch] if ((PBRFlags & PBR::Flags::CoatNormal) != 0)
			{
				entryNormalTS = normalize(TransformNormal(TexBackLightSampler.Sample(SampBackLightSampler, uvOriginal).xyz));
			}
			else
			{
				float3 entryNormalSample = TexNormalSampler.Sample(SampNormalSampler, uvOriginal).xyz;
#				if !defined(MODELSPACENORMALS)
				entryNormalSample = Math::ReconstructTwoChannelNormal(entryNormalSample);
#				endif
				entryNormalTS = normalize(TransformNormal(entryNormalSample));
			}
			entryNormal = normalize(mul(tbn, entryNormalTS));
			refractedViewDirection = -refract(-viewDirection, entryNormal, eta);
		}
		else
		{
			displacementParams.HeightScale *= PBRParams1.y;
		}
		mipLevel = ExtendedMaterials::GetMipLevel(uv, TexParallaxSampler);
		uv = ExtendedMaterials::GetParallaxCoords(viewPosition.z, uv, mipLevel, refractedViewDirection, tbnTr, screenNoise, TexParallaxSampler, SampParallaxSampler, 0, ExtendedMaterials::HeightSourceMeshParallax, displacementParams, applyMeshTV, meshOffset, parallaxSurfaceHeight);
		if (SharedData::extendedMaterialSettings.EnableShadows && parallaxShadowQuality > 0.0) {
			MESH_TV_HEIGHT(sh0, TexParallaxSampler, SampParallaxSampler, uv, mipLevel, 0);
#				if defined(SNOW_COVER)
			snowHeightSampled = true;
#				endif
		}
	}
#			endif  // !FACEGEN && (SKINNED || !MODELSPACENORMALS)
#		endif      // TRUE_PBR

#	elif defined(ENVMAP) || defined(MULTI_LAYER_PARALLAX) || defined(EYE)
	float4 envMaskSample;
	MESH_TV_SAMPLE(envMaskSample, TexEnvMaskSampler, SampEnvMaskSampler, uv);
	float envMaskBase = envMaskSample.x;
#	endif  // EMAT

	float2 diffuseUv = uv;

#	if defined(SPARKLE)
	diffuseUv = ProjectedUVParams2.yy * input.TexCoord0.zw;
#	endif  // SPARKLE

#	if defined(LANDSCAPE)
	// Normalise blend weights
	float totalWeight = input.LandBlendWeights1.x + input.LandBlendWeights1.y + input.LandBlendWeights1.z +
	                    input.LandBlendWeights1.w + input.LandBlendWeights2.x + input.LandBlendWeights2.y;
	if (landscapeSeams) {
		totalWeight += dot(LandscapeSeams::ExtraWeights, 1.0);
		if (totalWeight > 0.0)
			LandscapeSeams::ExtraWeights /= totalWeight;
	}
	if (totalWeight > 0.0) {
		input.LandBlendWeights1 /= totalWeight;
		input.LandBlendWeights2.xy /= totalWeight;
	}
	float3 blendedRGB = 0;
	float blendedAlpha = 0;
	float3 blendedNormalRGB = 0;
	float blendedNormalAlpha = 0;

#		if defined(TRUE_PBR)
	float4 blendedRMAOS = 0;
#		endif

#		if defined(EMAT)
	if (LANDSCAPE_PARALLAX_ENABLED) {
		float terrainMaxTexDim = 0.0;
		ExtendedMaterials::InitializeTerrainMipLevels(uv, mipLevels, terrainMaxTexDim);
		ExtendedMaterials::InitTerrainParallax(input, uv, displacementParams[0].HeightScale);

		displacementParams[1] = displacementParams[0];
		displacementParams[2] = displacementParams[0];
		displacementParams[3] = displacementParams[0];
		displacementParams[4] = displacementParams[0];
		displacementParams[5] = displacementParams[0];
#			if defined(TRUE_PBR)
		displacementParams[0].HeightScale *= PBRParams1.y;
		displacementParams[1].HeightScale *= LandscapeTexture2PBRParams.y;
		displacementParams[2].HeightScale *= LandscapeTexture3PBRParams.y;
		displacementParams[3].HeightScale *= LandscapeTexture4PBRParams.y;
		displacementParams[4].HeightScale *= LandscapeTexture5PBRParams.y;
		displacementParams[5].HeightScale *= LandscapeTexture6PBRParams.y;
#			endif

		DisplacementParams blendParams[EM_TERRAIN_LAYERS] = displacementParams;
#			if defined(SNOW_COVER) && defined(SNOW_DEFORMATION)
		[unroll] for (uint layer = 0; layer < EM_TERRAIN_LAYERS; ++layer)
			displacementParams[layer]
				.HeightScale *= 1.0 - snowBurial;
		ExtendedMaterials::terrainParallax.heightScale *= 1.0 - snowBurial;
		if (applySnow || !SharedData::extendedMaterialSettings.EnableHeightBlending)
			blendParams = displacementParams;
#			endif
		float weights[EM_TERRAIN_LAYERS];
		weights[0] = input.LandBlendWeights1.x;
		weights[1] = input.LandBlendWeights1.y;
		weights[2] = input.LandBlendWeights1.z;
		weights[3] = input.LandBlendWeights1.w;
		weights[4] = input.LandBlendWeights2.x;
		weights[5] = input.LandBlendWeights2.y;

		const bool doTerrainPom = ExtendedMaterials::TerrainHasAnyDisplacement() &&
		                          ExtendedMaterials::TerrainMaxWeightedHeightScale(input, blendParams) > 0.01;
		[branch] if (doTerrainPom)
		{
			uv = ExtendedMaterials::GetParallaxCoords(input, viewPosition.z, uv, mipLevels, viewDirection, tbnTr, screenNoise, displacementParams, blendParams, sharedOffset, parallaxSurfaceHeight, weights);
		}
#			if !defined(EM_TERRAIN_VT_LAND)  // the virtual texture bakes the height blend per page
		else if (SharedData::extendedMaterialSettings.EnableHeightBlending && viewPosition.z < 2048.0)
		{
			// Fades out over the same range as the parallax path's height blend (GetParallaxCoords).
			const float nearBlendToFar = smoothstep(1024.0 * 1024.0, 2048.0 * 2048.0, viewPosition.z * viewPosition.z);
			float unusedHeight;
			unusedHeight = ExtendedMaterials::GetTerrainHeight(screenNoise, input, uv, mipLevels, blendParams, sqrt(saturate(1.0 - nearBlendToFar)), input.LandBlendWeights1, input.LandBlendWeights2.EM_TERRAIN_WEIGHTS2_SWIZZLE, sharedOffset, weights);
		}
#			endif

		if (SharedData::extendedMaterialSettings.EnableHeightBlending) {
			input.LandBlendWeights1.x = weights[0];
			input.LandBlendWeights1.y = weights[1];
			input.LandBlendWeights1.z = weights[2];
			input.LandBlendWeights1.w = weights[3];
			input.LandBlendWeights2.x = weights[4];
			input.LandBlendWeights2.y = weights[5];
			// Height blending covers only the engine layers; scale them back to their share beside the borrowed ones.
			const float engineWeight = dot(input.LandBlendWeights1, 1.0) + input.LandBlendWeights2.x + input.LandBlendWeights2.y;
			if (landscapeSeams && engineWeight > 0.0) {
				const float engineScale = saturate(1.0 - dot(LandscapeSeams::ExtraWeights, 1.0)) / engineWeight;
				input.LandBlendWeights1 *= engineScale;
				input.LandBlendWeights2.xy *= engineScale;
			}
		}
		hasTerrainParallaxShadow =
			viewPosition.z < ExtendedMaterials::ParallaxCheapDistance &&
			ExtendedMaterials::TerrainHasAnyDisplacement() &&
			ExtendedMaterials::TerrainMaxWeightedHeightScale(input, displacementParams) > 0.01;
	}
#		endif  // EMAT
#	endif      // LANDSCAPE

#	if defined(WETNESS_EFFECTS)
	float2 wetnessParallaxOffset = 0.0;
#		if defined(EMAT)
#			if defined(TRUE_PBR) && !defined(LANDSCAPE) && !defined(LODLANDSCAPE)
	if ((PBRFlags & PBR::Flags::InterlayerParallax) != 0)
		parallaxSurfaceHeight.y = 0.0;
#			endif
	wetnessParallaxOffset = WetnessEffects::GetParallaxSampleOffset(uv - uvOriginal, uvOriginal_ddx, uvOriginal_ddy, parallaxSurfaceHeight.y);
#		endif
#		if !defined(MODELSPACENORMALS) && !defined(LANDSCAPE)
	WetnessEffects::WallRainState wetnessRainFlow = EvaluateWallRain(input, vertexNormal, inWorld, nearFactor, wetnessParallaxOffset, eyeIndex);
#		endif
#	endif

#	if defined(SPARKLE)
	diffuseUv = ProjectedUVParams2.yy * (input.TexCoord0.zw + (uv - uvOriginal));
#	else
	diffuseUv = uv;
#	endif  // SPARKLE

	float4 baseColor = 0;
	float4 normal = 0;
	float glossiness = 0;
#	if defined(CS_HAIR_SHADING)
	// A marked hair normal map (HairSpecular::NormalFlowMarker) holds the normal xy in RG and the flow xy in BA.
	const bool hairNormalFlow = (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::HairNormalFlow) != 0;
	float2 packedHairFlow = 0;
#	endif
#	if defined(CS_SKIN)
	SharedData::SkinData skinData = Skin::GetSkinData();
#		if defined(CS_SKIN_SHADING)
	const bool skinEnabled = skinData.skinParams.w > 0.0f;
#		else
	const bool skinEnabled = SharedData::skinData.skinParams.w > 0.0f;
#		endif
#		if defined(CS_SKIN_SHADING)
	float skinRoughness = 1;
	float skinSpecular = 1;
	float skinFuzzMask = 1;
	float skinWetMask = 1;
	float skinAO = 1;
#		endif
#	endif

	float4 rawRMAOS = 0;

	float4 glintParameters = 0;

#	if defined(LANDSCAPE)
#		if defined(EM_TERRAIN_VT_LAND)
	// The layers are blended once per page (TerrainVTBakePS) and sampled here at the displaced point. The
	// footprint is that of the undisplaced position, which shares the pixel's derivatives.
	const float2 vtDX = ddx(input.WorldPosition.xy);
	const float2 vtDY = ddy(input.WorldPosition.xy);
	float2 vtWorld = input.WorldPosition.xy + FrameBuffer::CameraPosAdjust[eyeIndex].xy;
	[branch] if (LANDSCAPE_PARALLAX_ENABLED && ExtendedMaterials::terrainParallax.valid)
	{
		vtWorld = ExtendedMaterials::TerrainParallaxWorld(uv);
	}
	const TerrainVT::Result vt = TerrainVT::Sample(vtWorld, vtDX, vtDY);
	// Nothing resident yet: neutral grey with the vertex normal; vertex colour applies below as always.
	blendedRGB = TerrainVT::DecodeAlbedo(vt.hit ? vt.albedo.rgb + (1.0 - vt.albedo.a) * 0.5 : 0.5);
	// A baked texel already carries the vertex tint (TerrainVTBakePS): keep only its brightness, the vertex AO.
	if (vt.hit && vt.albedo.a > 0.5)
		input.Color.rgb = max(max(input.Color.r, input.Color.g), input.Color.b);
	blendedAlpha = 1.0;
	const float4 vtNormal = vt.hit ? vt.normalGloss : float4(0.5, 0.5, 0.5, 0.0);
	const float2 vtNormalXY = vtNormal.xy * 2.0 - 1.0;
	blendedNormalRGB = float3(vtNormal.xy, sqrt(saturate(1.0 - dot(vtNormalXY, vtNormalXY))) * 0.5 + 0.5);
	blendedNormalAlpha = vtNormal.w;
#			if defined(RAYTRACED_ILLUMINATION) && !defined(TRUE_PBR)
	if (vt.hit && pbrTextures) {
		float pageGloss;
		TerrainVT::LegacySpecular(vt, shininess, pageGloss);
		blendedNormalAlpha = saturate(pageGloss);
	}
#			endif
#			if defined(TRUE_PBR)
	blendedRMAOS = vt.hit ? vt.rmaos : float4(1.0, 0.0, 1.0, 0.04);
#			endif
#		else
	{
		const LandscapeBlend landBlend = BlendLandscapeLayers(input, uv, landscapeSeams LANDSCAPE_OFFSET_ARG);
		blendedRGB = landBlend.rgb;
		blendedAlpha = landBlend.alpha;
		blendedNormalRGB = landBlend.normalRGB;
		blendedNormalAlpha = landBlend.normalAlpha;
#			if defined(TRUE_PBR)
		blendedRMAOS = landBlend.rmaos;
		glintParameters = landBlend.glint;
#			endif
	}
#		endif

	float4 rawBaseColor = float4(blendedRGB, blendedAlpha);
	baseColor = float4(Color::Albedo(blendedRGB), blendedAlpha);
	normal = float4(blendedNormalRGB, blendedNormalAlpha);
#		if defined(TRUE_PBR)
	rawRMAOS = blendedRMAOS;
#		endif
#	else  // Non-landscape code
	float4 rawBaseColor;
#		if defined(WORLD_MAP)
	MESH_TV_SAMPLE_BIAS(rawBaseColor, TexColorSampler, SampColorSampler, diffuseUv, false);
#			if defined(LODLANDNOISE)
	const float3 encodedLodDiffuse = rawBaseColor.rgb;
#			endif
	baseColor = float4(Color::Diffuse(rawBaseColor.rgb), rawBaseColor.a);
#		else
#			if defined(LODLANDNOISE)
	MESH_TV_SAMPLE_BIAS(rawBaseColor, TexColorSampler, SampColorSampler, diffuseUv, false);
	const float3 encodedLodDiffuse = rawBaseColor.rgb;
	rawBaseColor.rgb = Color::DiffuseToWorking(encodedLodDiffuse);
#			else
	MESH_TV_SAMPLE_BIAS(rawBaseColor, TexColorSampler, SampColorSampler, diffuseUv, true);
#			endif
#			if defined(FUR_SHELLS)
	[branch] if (FurShells::ShellColor > 0.0 && input.FurShell > 0.0)
		rawBaseColor.rgb = lerp(rawBaseColor.rgb, Color::DiffuseToWorking(furSample.rgb, pbrTextures), FurShells::ShellColor);
#			endif
	baseColor = float4(Color::Albedo(rawBaseColor.rgb), rawBaseColor.a);
#			if defined(RAYTRACED_ILLUMINATION) && !defined(TRUE_PBR)
	if (pbrTextures)
		baseColor.rgb = Color::LinearToPBRMaterial(baseColor.rgb);
#			endif
#		endif
	float4 normalColor;
	MESH_TV_SAMPLE_BIAS(normalColor, TexNormalSampler, SampNormalSampler, uv, false);
#		if (defined(TRUE_PBR) || defined(CS_SKIN_SHADING)) && !defined(MODELSPACENORMALS)
	normalColor.xyz = Math::ReconstructTwoChannelNormal(normalColor.xyz);
#		elif defined(RAYTRACED_ILLUMINATION) && !defined(MODELSPACENORMALS)
	if (pbrTextures)
		normalColor.xyz = Math::ReconstructTwoChannelNormal(normalColor.xyz);
#		endif
#		if defined(CS_HAIR_SHADING)
	if (hairNormalFlow) {
		packedHairFlow = normalColor.zw;
		normalColor.xyz = Math::ReconstructTwoChannelNormal(float3(normalColor.xy, 0.0f));
		normalColor.w = 0.0f;  // A holds flow y, not a specular or reflection mask
	}
#		endif
	normal = normalColor;
#		if defined(TRUE_PBR)
	MESH_TV_SAMPLE_BIAS(rawRMAOS, TexRMAOSSampler, SampRMAOSSampler, diffuseUv, false);
	rawRMAOS *= float4(PBRParams1.x, 1, 1, PBRParams1.z);
	if ((PBRFlags & PBR::Flags::Glint) != 0) {
		glintParameters = MultiLayerParallaxData;
	}
#		endif
#	endif

#	if defined(LOD_BLENDING)
#		if defined(LODOBJECTS) || defined(LODOBJECTSHD)
	baseColor.xyz = pow(abs(baseColor.xyz), SharedData::lodBlendingSettings.LODObjectGamma) * SharedData::lodBlendingSettings.LODObjectBrightness;
#		elif defined(LODLANDSCAPE)
	baseColor.xyz = pow(abs(baseColor.xyz), SharedData::lodBlendingSettings.LODTerrainGamma) * SharedData::lodBlendingSettings.LODTerrainBrightness;
#		endif
#	endif  // LOD_BLENDING

#	if defined(CS_SKIN_SHADING)
	float4 skinsk = 0;
	float4 skinExtra = 1;
	float4 skinWetnessSample = 0;
	bool hasSkinExtra = Skin::skinMaterialFlags.x > 0.5f;
	bool hasSkinWetness = Skin::skinMaterialFlags.y > 0.5f;
	if (skinEnabled && Skin::skinMaterialFlags.w > 0.5f) {
		skinsk = TexRimSoftLightWorldMapOverlaySampler.Sample(SampRimSoftLightWorldMapOverlaySampler, uv);
	}
	float4 skinWetnessNormal = float4(0.5f, 0.5f, 1.f, 1.f);
	// Auto-found `_wet` files may be grayscale height maps, and their mask only gates the wet normal.
	static const float LegacyWetFlag = 2.0f;
	static const float GrayscaleMinAlpha = 253.0f / 255.0f;
	static const float GrayscaleMaxSpread = 8.0f / 255.0f;
	bool legacyWetness = Skin::skinMaterialFlags.y == LegacyWetFlag;
	bool skinWetNormalOff = false;

	if (hasSkinExtra && skinEnabled) {
		skinExtra = TexSkinExtraSampler.Sample(SampColorSampler, uv);
		skinRoughness = skinExtra.x;
		skinFuzzMask = skinExtra.y;
		skinAO = skinExtra.z;
		skinSpecular = skinExtra.w;
	}
	if (hasSkinWetness && skinEnabled) {
		skinWetnessSample = TexSkinWetnessSampler.Sample(SampColorSampler, uv);
		bool redOnly = skinWetnessSample.y == 0.0f && skinWetnessSample.z == 0.0f;
		float colorSpread = max(skinWetnessSample.x, max(skinWetnessSample.y, skinWetnessSample.z)) - min(skinWetnessSample.x, min(skinWetnessSample.y, skinWetnessSample.z));
		bool grayscale = colorSpread <= GrayscaleMaxSpread && skinWetnessSample.w >= GrayscaleMinAlpha;
		if (legacyWetness && (redOnly || grayscale)) {
			skinWetMask = skinWetnessSample.x;
			skinWetnessNormal.xyz = CalculateNormalFromHeight(skinWetMask, skinData.wetParams.w * 0.0001f, uv) * 0.5f + 0.5f;
		} else {
			skinWetnessNormal.xyz = skinWetnessSample.xyz;
			skinWetMask = saturate(skinWetnessSample.w);
		}
		if (legacyWetness) {
			skinWetNormalOff = skinWetMask == 0.0f;
			skinWetMask = 1.0f;
		}
	} else {
		skinWetMask = 1.0;
	}
#	endif

#	if defined(MODELSPACENORMALS)
#		if defined(LODLANDNOISE)
	normal.xyz = normal.xzy - 0.5.xxx;
	float3 lodLandNoiseMultiplier = GetLodLandNoiseMultiplier(ENABLE_LL ? encodedLodDiffuse : baseColor.xyz, uv);
#			if defined(SNOW_COVER)
	if (!SnowCover::IsActive())
#			endif
		baseColor.xyz *= lodLandNoiseMultiplier;
	normal.xyz *= 2;
	normal.w = 1;
	glossiness = 0;
#		elif defined(LODLANDSCAPE)
	normal.xyz = 2.0.xxx * (-0.5.xxx + normal.xzy);
	normal.w = 1;
	glossiness = 0;
#		else
	normal.xyz = normal.xzy * 2.0.xxx + -1.0.xxx;
	normal.w = 1;
	glossiness = TexSpecularSampler.Sample(SampSpecularSampler, uv).x;
#		endif  // LODLANDNOISE
#	else
	normal.xyz = TransformNormal(normal.xyz);
	glossiness = normal.w;
#	endif  // MODELSPACENORMALS

#	if defined(EM_LOD_TERRAIN) && !defined(TRUE_PBR)
	// LOD land never runs the TruePBR permutation; where its page was baked from TruePBR land, it shades its
	// specular as PBR from the page's RMAOS (weight: that page's coverage) so it matches the loaded land.
	float4 lodPbrRmaos = 0;
	float lodPbrWeight = 0;
#	endif
#	if defined(EM_LOD_TERRAIN)
	{
		// Pages baked from the real landscape layers replace the LOD diffuse (and its noise) where resident.
		// The page albedo is premultiplied by its coverage, which is 0 where no layers were baked.
		const TerrainVT::Result lodTerrain = TerrainVT::Sample(input.WorldPosition.xy + FrameBuffer::CameraPosAdjust[eyeIndex].xy, ddx(input.WorldPosition.xy), ddy(input.WorldPosition.xy));
		const float coverage = lodTerrain.hit ? lodTerrain.albedo.a : 0.0;
		if (coverage > 0.0) {
			baseColor.rgb = lerp(baseColor.rgb, Color::Albedo(TerrainVT::DecodeAlbedo(lodTerrain.albedo.rgb / coverage)), coverage);
#		if defined(LODLANDNOISE)
			lodLandNoiseMultiplier = lerp(lodLandNoiseMultiplier, 1.0, coverage);
#		endif
			// The page albedo carries the land's vertex tint; the LOD mesh's own vertex colour would darken it twice.
			input.Color.rgb = lerp(input.Color.rgb, 1.0, coverage);
			// The page normal is tangent space on loaded land's basis (tangent +x, bitangent +y), here
			// rebuilt around the LOD land's model-space normal.
			const float3 lodNormal = normalize(normal.xyz);
			const float3 tangent = normalize(float3(1.0, 0.0, 0.0) - lodNormal * lodNormal.x);
			const float3 bitangent = cross(lodNormal, tangent);
			const float2 detailXY = lodTerrain.normalGloss.xy * 2.0 - 1.0;
			const float3 detail = tangent * detailXY.x + bitangent * detailXY.y + lodNormal * sqrt(saturate(1.0 - dot(detailXY, detailXY)));
			normal.xyz = lerp(normal.xyz, normalize(detail) * length(normal.xyz), coverage);
#		if !defined(TRUE_PBR)
			// Specular as loaded land.
			float pageShininess, pageGloss;
			TerrainVT::LegacySpecular(lodTerrain, pageShininess, pageGloss);
			shininess = lerp(shininess, pageShininess, coverage);
			glossiness = lerp(glossiness, pageGloss, coverage);
			// A legacy page stores its specular power in normalGloss.z; a TruePBR page leaves it 0 (TerrainVT::PbrShare).
			lodPbrRmaos = lodTerrain.rmaos;
			lodPbrWeight = TerrainVT::PbrShare(lodTerrain.normalGloss.z) * coverage;
#		endif
		}
	}
#	endif

#	if defined(WORLD_MAP)
	normal.xyz = GetWorldMapNormal(input, normal.xyz, rawBaseColor.xyz);
#	endif  // WORLD_MAP

#	if defined(DETAIL_MAPS) && !defined(MODELSPACENORMALS) && !defined(LANDSCAPE) && !defined(FUR_SHELLS)
	float3 detailPosition = input.WorldPosition.xyz;
#		if defined(VR)
	// Both eyes use the head center so distance fading agrees across stereo views.
	detailPosition += FrameBuffer::CameraPosAdjust[eyeIndex].xyz -
	                  0.5 * (FrameBuffer::CameraPosAdjust[0].xyz + FrameBuffer::CameraPosAdjust[1].xyz);
#		endif
	DetailMaps::Detail detailSample = DetailMaps::GetDetail(uv, length(detailPosition), SampColorSampler);
	baseColor.xyz *= detailSample.Albedo;
	normal.xyz = DetailMaps::ApplyNormal(normal.xyz, detailSample);
#		if defined(TRUE_PBR)
	rawRMAOS.x = saturate(rawRMAOS.x + detailSample.Roughness);
#		else
	glossiness = saturate(glossiness * (1.0 - detailSample.Roughness));
#		endif
#	endif

#	if defined(EMAT_ENVMAP)
	complexMaterial = complexMaterial && complexMaterialColor.y > (4.0 / 255.0);
	shininess = lerp(shininess, shininess * complexMaterialColor.y, complexMaterial);
	if (complexMaterial) {
		complexSpecular = lerp(1.0, baseColor.xyz, complexMaterialColor.z);
#		if defined(VANILLA_FRESNEL)
		complexSpecular = saturate(complexSpecular * (SharedData::vanillaFresnelSettings.Enable ? SharedData::vanillaFresnelSettings.ComplexMaterialF0Multiplier : 1.0));
#		endif
		baseColor.xyz = lerp(baseColor.xyz, 0.0, complexMaterialColor.z);
	}
#	endif  // defined (EMAT) && defined(ENVMAP)

#	if defined(FACEGEN)
	if (!SharedData::linearLightingSettings.enableLinearLighting) {
		baseColor.xyz = GetFacegenBaseColor(baseColor.xyz, uv);
	} else {
		float3 linearSrgbBaseColor = ENABLE_ACEScg ? AP1TosRGB(baseColor.xyz) : baseColor.xyz;
		baseColor.xyz = Color::GamutTransform(Color::SkyrimGammaToLinear(GetFacegenBaseColor(Color::LinearToSkyrimGamma(linearSrgbBaseColor), uv)));
	}
#	elif defined(FACEGEN_RGB_TINT)
	if (!SharedData::linearLightingSettings.enableLinearLighting) {
		baseColor.xyz = GetFacegenRGBTintBaseColor(baseColor.xyz, uv);
	} else {
		float3 linearSrgbBaseColor = ENABLE_ACEScg ? AP1TosRGB(baseColor.xyz) : baseColor.xyz;
		baseColor.xyz = Color::GamutTransform(Color::SkyrimGammaToLinear(GetFacegenRGBTintBaseColor(Color::LinearToSkyrimGamma(linearSrgbBaseColor), uv)));
	}
#	endif  // FACEGEN

#	if defined(FUR_SHELLS)
	if (input.FurShell > 0.0)
		baseColor.xyz *= FurShells::GetDarkening(input.FurShell, furFacing) * FurShells::GetWetDarkening(GetFurWet());
	if (input.FurShell > 0.0 && FurShells::TouchDebug > 0.0) {
		const float4 touchDebug = FurShells::GetTouchDebugColor(input.FurTouch);
		baseColor.xyz = lerp(baseColor.xyz, touchDebug.rgb, touchDebug.a);
	}
#	endif

#	if defined(CS_SKIN_SHADING)
	if (skinEnabled) {
		baseColor.xyz = baseColor.xyz * skinData.skinParams2.w;
	}
#	endif  // CS_SKIN

#	if defined(CS_HAIR_SHADING)
	// Vertex RGB is an ordinary colour over the NPC hair colour; black marks an accessory that takes neither.
	const float hairTintWeight = Hair::GetTintWeight(input.Color.xyz);
	const float3 hairTint = lerp(1, Color::AuthoredColor(TintColor.xyz), hairTintWeight);
	const float3 hairVertexColor = lerp(1, Color::AuthoredColor(input.Color.xyz), hairTintWeight);

	if (SharedData::hairSpecularSettings.Enabled) {
		// Before the mode step, so the vertex colour gets the same Marschner compensation as the texture and tint.
		baseColor.xyz *= hairTint * hairVertexColor;
		baseColor.xyz = Hair::GetHairBaseColor(baseColor.xyz);
	}

	float3 sampledHairFlow = 0;
	bool useHairFlowMap = false;
	if (hairNormalFlow) {
		sampledHairFlow = float3(packedHairFlow * 2.0f - 1.0f, 0.0f);
		useHairFlowMap = true;
	} else if (HasBackLighting() && SharedData::hairSpecularSettings.Enabled) {
		// Without the marker, a back light texture larger than 32 px with nonzero RG is read as the flow map.
		uint2 hairFlowDimensions = uint2(0, 0);
		sampledHairFlow = float3(TexBackLightSampler.Sample(SampBackLightSampler, uv).xy, 0.5f);
		TexBackLightSampler.GetDimensions(hairFlowDimensions.x, hairFlowDimensions.y);
		useHairFlowMap = (sampledHairFlow.x > 0.0 || sampledHairFlow.y > 0.0) && hairFlowDimensions.x > 32 && hairFlowDimensions.y > 32;
		sampledHairFlow = useHairFlowMap ? sampledHairFlow * 2.0f - 1.0f : float3(0.5f, 0.5f, 0.5f);
	}
#	endif

#	if defined(DO_ALPHA_TEST) && !defined(SPARKLE) && !defined(LANDSCAPE)
	float alpha = baseColor.w;
#		if defined(EMAT) && !defined(LANDSCAPE)
#			if defined(PARALLAX)
	alpha = TexColorSampler.SampleBias(SampColorSampler, uvOriginal, SharedData::MipBias).w;
#			elif defined(TRUE_PBR)
	[branch] if (PBRParallax)
	{
		alpha = TexColorSampler.SampleBias(SampColorSampler, uvOriginal, SharedData::MipBias).w;
	}
#			endif
#		endif
#		if defined(DO_ALPHA_TEST)
	[branch] if ((Permutation::PixelShaderDescriptor & Permutation::LightingFlags::AdditionalAlphaMask) != 0)
	{
		uint2 alphaMask = input.Position.xy;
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

		float testTmp = 0;
		if (MaterialData.z - maskValues[alphaMask.x] < 0) {
			discard;
		}
	}
	else
#		endif  // defined(DO_ALPHA_TEST)
	{
		alpha *= MaterialData.z;
	}
#		if !(defined(TREE_ANIM) || defined(LODOBJECTSHD) || defined(LODOBJECTS))
	alpha *= input.Color.w;
#		endif  // !(defined(TREE_ANIM) || defined(LODOBJECTSHD) || defined(LODOBJECTS))
#		if defined(DO_ALPHA_TEST)
#			if defined(DEPTH_WRITE_DECALS)
	if (alpha - 0.0156862754 < 0) {
		discard;
	}
	alpha = saturate(1.05 * alpha);
#			endif  // DEPTH_WRITE_DECALS
	if (alpha - AlphaTestRefRS < 0) {
		discard;
	}
#		endif  // DO_ALPHA_TEST
#	endif

#	if !defined(TRUE_PBR)
	float4 backLightColor = 0.0;
	float4 rimSoftLightColor = 0.0;
#		if !defined(LANDSCAPE)
	[branch] if (HasBackLighting())
	{
		backLightColor = TexBackLightSampler.Sample(SampBackLightSampler, uv);
#			if defined(CS_HAIR_SHADING)
		// The back light texture was the flow map; a marked mesh takes flow from its normal map instead.
		if (useHairFlowMap && !hairNormalFlow) {
			backLightColor = 0.0f;
		}
#			endif
	}

	[branch] if (HasRimLighting() || HasSoftLighting())
	{
		rimSoftLightColor = TexRimSoftLightWorldMapOverlaySampler.Sample(SampRimSoftLightWorldMapOverlaySampler, uv);
	}
#		endif
#	endif

	uint numLights = min(7, uint(NumLightNumShadowLight.x));
	uint numShadowLights = min(4, uint(NumLightNumShadowLight.y));

#	if defined(MODELSPACENORMALS) && !defined(SKINNED)
	float3 worldNormal = normal.xyz;
	float3x3 tbnTr = ReconstructTBN(input.WorldPosition.xyz, worldNormal, screenUV);
#	else
	float3 worldNormal = normalize(mul(tbn, normal.xyz));
#		if defined(TREE_ANIM) && !defined(TRUE_PBR) && !defined(VR)
#			if defined(SNOW_COVER)
#				define TREE_SNOW_COVERAGE_NORMAL
	float3 treeSnowCoverageNormal = worldNormal;
#			endif
	float3 viewNormal = normalize(FrameBuffer::WorldToView(worldNormal, false, eyeIndex));
	viewNormal = float3(viewNormal.xy, -abs(viewNormal.z));
	worldNormal = normalize(FrameBuffer::ViewToWorld(viewNormal, false, eyeIndex));
#		elif defined(TREE_ANIM)
	// VR must keep tree normals eye/view independent.
#		endif

#		if defined(SPARKLE)
	float3 projectedNormal = normalize(mul(tbn, float3(ProjectedUVParams2.xx * normal.xy, normal.z)));
#		endif  // SPARKLE
#	endif      // defined (MODELSPACENORMALS) && !defined (SKINNED)

#	if defined(CS_SKIN_SHADING)
#		if defined(WETNESS_EFFECTS)
	float3 skinWetNormal = worldNormal.xyz;
	float skinWetness = 0.0f;
#		endif
	[branch] if (skinEnabled)
	{
#		if defined(WETNESS_EFFECTS)
#			if defined(FACEGEN)
		float2 wetUV = uv;
#			else
		float2 wetUV = uv * skinData.skinDetailParams.y;
#			endif
		float2 dynamicWet = Skin::GetWetness(input.WorldPosition.z + SharedData::GetWorldEyePosition(eyeIndex).z, worldNormal.xyz);
		skinWetness = Skin::PerlinNoise(wetUV, skinData.wetParams.x, skinData.wetParams.y, skinData.wetParams.z, clamp(dynamicWet.x + dynamicWet.y + skinData.skinParams2.y, 0.f, 2.f)) * skinWetMask * skinData.physicalParams.w;
		float3 heightWetNormal = CalculateNormalFromHeight(skinWetness, skinData.wetParams.w * 0.0005, uv);
#		endif
		float2 detailUV = uv * skinData.skinDetailParams.x;
#		if defined(MODELSPACENORMALS)
		const float3x3 tbnTr = Skin::SurfaceBasis(input.WorldPosition.xyz, worldNormal, uv);
		const float3x3 tbn = transpose(tbnTr);
		const float3 tangentNormal = mul(tbnTr, worldNormal.xyz);
#		else
		const float3 tangentNormal = normal.xyz;
#		endif  // MODELSPACENORMALS
		float3 combinedTangentNormal = tangentNormal;
		if (skinData.skinDetailParams.w > 0.0f) {
			float3 detailNormal = Skin::TexSkinDetailNormal.SampleBias(Skin::DetailSampler, detailUV, SharedData::MipBias).rgb * 2.0f - 1.0f;
			bool normalOnly = Skin::skinMaterialFlags.z > 0.5f;
			if (normalOnly)
				detailNormal.z = sqrt(saturate(1.0f - dot(detailNormal.xy, detailNormal.xy)));
			float detailMask = normalOnly ? 1.0f : saturate(Skin::TexSkinDetailNormal.SampleBias(SampNormalSampler, uv, SharedData::MipBias).a);
			float detailWeight = skinData.skinDetailParams.z * detailMask;
			if (detailWeight != 0.0f) {
				detailNormal = normalize(float3(detailNormal.xy * detailWeight, max(detailNormal.z, 1e-4f)));
				combinedTangentNormal = normalize(ReorientNormal(tangentNormal, detailNormal));
				worldNormal.xyz = normalize(mul(tbn, combinedTangentNormal));
			}
		}
#		if defined(WETNESS_EFFECTS)
		if (skinWetness > 0.0f) {
			float3 wetNormal = heightWetNormal;
			if (hasSkinWetness) {
				float3 wetMaskNormal = (skinWetnessNormal.xyz * 2.0 - 1.0);
				wetNormal = ReorientNormal(wetMaskNormal, wetNormal);
			}
			if (skinData.skinParams2.y > 1.0f) {
				wetNormal = lerp(wetNormal, tangentNormal, saturate(skinData.skinParams2.y - 1.0f));
			}
			float3 combinedWetNormal = skinWetNormalOff ? combinedTangentNormal : normalize(ReorientNormal(combinedTangentNormal, wetNormal));
			skinWetNormal = normalize(lerp(worldNormal.xyz, mul(tbn, combinedWetNormal), saturate(skinWetness)));
		}
#		endif
	}
#	endif  // CS_SKIN

	float projectedMaterialWeight = 0;

#	if defined(PBR_MATO)
	ProjectedLayer projection = (ProjectedLayer)0;
	projection.normal = worldNormal;
	float3 baseWorldNormal = worldNormal;

	// Terrain replaces part of the base layer; the projection keeps the mesh tint and vertex AO.
	const float3 projectedVertexColor = input.Color.rgb;
#	endif

	float projWeight = 0;

#	if defined(PROJECTED_UV)
#		if defined(PROJECTED_MLP)
	// Project onto the combined surface so the inner layer cannot show through full MATO coverage.
	baseColor.xyz = BlendMultilayerParallax(baseColor, uv, normalColor.xyz, viewDirection, tbn, dot(worldNormal, viewDirection));
#		endif
	float3 projWorldPos = input.WorldPosition.xyz + FrameBuffer::CameraPosAdjust[eyeIndex].xyz;
	float3 triFaceNormal = normalize(-cross(ddx(input.WorldPosition.xyz), ddy(input.WorldPosition.xyz)));
	float3 triWeights = Triplanar::GetWeights(tbnTr[2], triFaceNormal);
	float projNoise = Triplanar::Sample(TexCharacterLightProjNoiseSampler, SampCharacterLightProjNoiseSampler, projWorldPos, triWeights, ProjectedUVParams.z).x;
	float3 texProj = normalize(input.TexProj);
#		if defined(TREE_ANIM) || defined(LODOBJECTSHD)
	float vertexAlpha = 1;
#		else
	float vertexAlpha = input.Color.w;
#		endif  // defined (TREE_ANIM) || defined (LODOBJECTSHD)
	projWeight = -ProjectedUVParams.x * projNoise + (dot(worldNormal.xyz, texProj) * vertexAlpha - ProjectedUVParams.w);
#		if defined(LODOBJECTSHD)
	projWeight += (-0.5 + input.Color.w) * 2.5;
#		endif  // LODOBJECTSHD
#		if defined(TREE_SNOW_COVERAGE_NORMAL)
	const float treeSnowProjWeight = projWeight + (dot(treeSnowCoverageNormal, texProj) - dot(worldNormal.xyz, texProj)) * vertexAlpha;
#		endif
#		if defined(SPARKLE)
	if (projWeight < 0)
		discard;

	rawBaseColor = Triplanar::SampleStochasticBias(TexColorSampler, SampColorSampler, projWorldPos, triWeights, ProjectedUVParams2.y, SharedData::MipBias, screenNoise);
	baseColor = float4(Color::Diffuse(rawBaseColor.rgb), rawBaseColor.a);
	worldNormal.xyz = projectedNormal;
#		elif !defined(FACEGEN) && !defined(PARALLAX) && (!defined(MULTI_LAYER_PARALLAX) || defined(PROJECTED_MLP))
	if (ProjectedUVParams3.w > 0.5) {
		float diffuseNormalScale = ProjectedUVParams3.x * ProjectedUVParams.z;
		float3 projNormal = TransformNormal(Triplanar::SampleStochastic(TexProjNormalSampler, SampProjNormalSampler, projWorldPos, triWeights, diffuseNormalScale, screenNoise).xyz);
		float detailNormalScale = ProjectedUVParams3.y * ProjectedUVParams.z;
		float3 projDetailNormal = Triplanar::SampleStochastic(TexProjDetail, SampProjDetailSampler, projWorldPos, triWeights, detailNormalScale, screenNoise).xyz;
		float3 finalProjNormal = normalize(TransformNormal(projDetailNormal) * float3(1, 1, projNormal.z) + float3(projNormal.xy, 0));
		const float3 projectedTexture = Triplanar::SampleStochastic(TexProjDiffuseSampler, SampProjDiffuseSampler, projWorldPos, triWeights, diffuseNormalScale, screenNoise).xyz;
		const bool projectedTextureIsSRGB = (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::ProjectedTextureIsSRGB) != 0;
#			if defined(PBR_MATO)
		float3 projBaseColor = GetProjectedPBRDiffuse(projectedTexture, ProjectedUVParams2.xyz, ProjectedColorScale, projectedTextureIsSRGB);
#			else
		float3 projBaseColor = Color::ProjectedDiffuse(projectedTexture, ProjectedUVParams2.xyz, MaterialObjectRGBScale.xyz, projectedTextureIsSRGB);
#			endif
		projectedMaterialWeight = smoothstep(0, 1, 5 * (0.1 + projWeight));
#			if defined(TRUE_PBR)
		rawRMAOS.xyw = lerp(rawRMAOS.xyw, float3(ParallaxOccData.x, 0, ParallaxOccData.y), projectedMaterialWeight);
		float4 projectedGlintParameters = 0;
		if ((PBRFlags & PBR::Flags::ProjectedGlint) != 0) {
			projectedGlintParameters = SparkleParams;
		}
		glintParameters = lerp(glintParameters, projectedGlintParameters, projectedMaterialWeight);
#			endif  // TRUE_PBR
#			if defined(LOD_BLENDING) && (defined(LODOBJECTS) || defined(LODOBJECTSHD))
		projBaseColor.xyz = pow(abs(projBaseColor.xyz), SharedData::lodBlendingSettings.LODObjectSnowGamma) * SharedData::lodBlendingSettings.LODObjectSnowBrightness;
#			endif  // LOD_BLENDING

		float3 projectedWorldNormal = normalize(mul(transpose(tbnTr), finalProjNormal));
#			if defined(TREE_SNOW_COVERAGE_NORMAL)
		treeSnowCoverageNormal = normalize(lerp(treeSnowCoverageNormal, ReorientNormal(projectedWorldNormal, treeSnowCoverageNormal, tbnTr[2]), smoothstep(0, 1, 5 * (0.1 + treeSnowProjWeight))));
#			endif
#			if defined(SKINNED) || !defined(MODELSPACENORMALS)
		projectedWorldNormal = ReorientNormal(projectedWorldNormal, worldNormal, tbnTr[2]);
#			endif
		worldNormal = normalize(lerp(worldNormal, projectedWorldNormal, projectedMaterialWeight));

#			if defined(PBR_MATO)
		projection.normal = projectedWorldNormal;
		projection.material.BaseColor = projBaseColor;
#			else
		baseColor.xyz = lerp(baseColor.xyz, projBaseColor, projectedMaterialWeight);
#			endif
	} else {
		if (projWeight > 0) {
#			if defined(PBR_MATO)
			// The color-only projection uses a hard mask and the underlying normal.
			projectedMaterialWeight = 1;
			projection.material.BaseColor = Color::AuthoredColor(ProjectedUVParams2.xyz * max(0, ProjectedColorScale));
#			else
#				if defined(ILLUMINATION_WINTER)
			projectedMaterialWeight = 1.0f;
#				endif
			baseColor.xyz = Color::AuthoredColor(ProjectedUVParams2.xyz);
#				if !defined(TRUE_PBR)
			baseColor.xyz = Color::EnbColorPow(baseColor.xyz);
#				endif
#			endif
		}
	}

#			if defined(PBR_MATO)
	projection.weight = projectedMaterialWeight;
#			endif
#		endif  // SPARKLE

#	endif  // PROJECTED_UV

#	if defined(WORLD_MAP)
	baseColor.xyz = GetWorldMapBaseColor(rawBaseColor.xyz, baseColor.xyz, projWeight);
#	endif  // WORLD_MAP

	float3 localShadowPosition = input.WorldPosition.xyz;
#	if defined(ILLUMINATION_DIRECT_RECEIVER)
	bool terrainContact = false;
#	endif
#	if defined(EM_TERRAIN_VT_OBJECTS)
	// The last units above the ground (LAND heights) take the ground's material from the terrain virtual texture, so
	// the contact shows no seam; noise makes the edge wander rather than trace a contour line.
#		if defined(MODELSPACENORMALS)
	const float3 surfaceNormal = worldNormal;
#		else
	const float3 surfaceNormal = tbnTr[2];
#		endif
	// Steep faces sample the ground unfolded about the contact line: a point h above the ground reads the ground
	// h * tan(slope / 2) further in (h along the face from the contact), so the texture climbs the face unstretched.
	const float2 groundFold = -surfaceNormal.xy / (1.0 + saturate(surfaceNormal.z));
	const float2 groundDX = ddx(input.WorldPosition.xy) + groundFold * ddx(input.WorldPosition.z);
	const float2 groundDY = ddy(input.WorldPosition.xy) + groundFold * ddy(input.WorldPosition.z);
	// Menu models are not placed in the world, so CameraPosAdjust gives them no absolute position to find the ground with.
	[branch] if ((inWorld || inReflection) && SharedData::terrainBlendingSettings.Enabled && (Permutation::ExtraFeatureDescriptor & Permutation::ExtraFeatureFlags::TerrainNoBlend) == 0)
	{
		const float3 absolutePosition = input.WorldPosition.xyz + FrameBuffer::CameraPosAdjust[eyeIndex].xyz;
		float groundZ;
		float3 groundNormal;
		[branch] if (!LodTerrainHidden(absolutePosition.xy) && LodTerrainElevation(absolutePosition.xy, groundZ, groundNormal))
		{
			// A face parallel to the ground meets it along its edges, not across its area: measured by height, a full
			// band would cover a flat rock lying on the ground, so faces within ~8 degrees of the ground get a quarter of
			// it. Embedded rocks meet the ground on shallow faces (20-30 degrees), which keep the full band.
			const float band = EM_TERRAIN_OBJECT_BLEND * lerp(1.0, 0.25, smoothstep(0.95, 0.99, dot(surfaceNormal, groundNormal)));
			const float height = absolutePosition.z - groundZ;
			const float edgeNoise = Random::ValueNoise2D(absolutePosition.xy * (1.0 / 24.0)) * 0.67 + Random::ValueNoise2D(absolutePosition.xy * (1.0 / 6.0)) * 0.33;
			const float aboveGround = height - (edgeNoise - 0.5) * band;
			[branch] if (aboveGround < band)
			{
				const TerrainVT::Result ground = TerrainVT::Sample(absolutePosition.xy + groundFold * clamp(height, 0.0, band), groundDX, groundDY);
				// Height blend with the object's luminance against its local mean (a coarse mip) as height: bright relief
				// stands above the ground and dark crevices fill first, so high-contrast surfaces keep their shapes.
				const float localMean = Color::RGBToLuminance(Color::DiffuseToWorking(TexColorSampler.SampleBias(SampColorSampler, diffuseUv, 6.0).rgb, pbrTextures));
				const float relief = clamp(Color::RGBToLuminance(rawBaseColor.rgb) / max(localMean, 1e-3) - 1.0, -1.0, 1.0);
				const float blend = (1.0 - smoothstep(0.0, band, aboveGround + relief * band * 0.5)) * (ground.hit ? ground.albedo.a : 0.0);
				[branch] if (blend > 0.0)
				{
#		if defined(ILLUMINATION_DIRECT_RECEIVER)
					terrainContact = true;
#		endif
#		if defined(PBR_MATO)
					// Terrain covers both layers. Normalize its share of the base before the final projection blend.
					projection.weight *= 1.0 - blend;
					const float baseBlend = blend / max(blend, 1.0 - projection.weight);
#		else
					const float baseBlend = blend;
#		endif
					baseColor.rgb = lerp(baseColor.rgb, Color::Albedo(TerrainVT::DecodeAlbedo(ground.albedo.rgb / ground.albedo.a)), baseBlend);
					// The page albedo carries the land's vertex tint in place of the object's.
					input.Color.rgb = lerp(input.Color.rgb, 1.0, baseBlend);
					// The page normal is tangent space on the land's basis (tangent +x, bitangent +y), rebuilt around the ground normal.
					const float3 groundTangent = normalize(float3(1.0, 0.0, 0.0) - groundNormal * groundNormal.x);
					const float2 detailXY = ground.normalGloss.xy * 2.0 - 1.0;
					const float3 detail = groundTangent * detailXY.x + cross(groundNormal, groundTangent) * detailXY.y + groundNormal * sqrt(saturate(1.0 - dot(detailXY, detailXY)));
					worldNormal = normalize(lerp(worldNormal, detail, blend));
#		if defined(TREE_SNOW_COVERAGE_NORMAL)
					treeSnowCoverageNormal = normalize(lerp(treeSnowCoverageNormal, detail, blend));
#		endif
#		if defined(PBR_MATO)
					baseWorldNormal = normalize(lerp(baseWorldNormal, detail, baseBlend));
#		endif
#		if defined(TRUE_PBR)
					rawRMAOS = lerp(rawRMAOS, TerrainVT::PbrRmaos(ground), blend);
#		else
					float groundShininess, groundGloss;
					TerrainVT::LegacySpecular(ground, groundShininess, groundGloss);
					shininess = lerp(shininess, groundShininess, baseBlend);
					glossiness = lerp(glossiness, groundGloss, baseBlend);
#		endif
				}
			}
		}
	}
#	elif defined(DEFERRED) && !defined(LANDSCAPE) && defined(TERRAIN_BLENDING_OBJECTS)
	// Terrain Blending fades terrain over the part of an object below the terrain surface, where the scene
	// depth holds the terrain. Light that part like the terrain it fades into: bend its normal up, and take
	// local shadows at the visible surface, since terrain occludes the buried point in the shadow maps.
	[branch] if (SharedData::terrainBlendingSettings.Enabled)
	{
		const float visibleRawDepth = SharedData::DepthTexture.Load(int3(input.Position.xy, 0)).x;
		const float visibleDepth = SharedData::GetScreenDepth(visibleRawDepth);
		const float fartherRawDepth = saturate(visibleRawDepth + (FrameBuffer::IsReverseProjection(eyeIndex) ? -TerrainBlending::BlendedDepthQuantizationStep : TerrainBlending::BlendedDepthQuantizationStep));
		// Compare rasterized depths, not view z: some engine batches use a compressed viewport depth range to draw over coplanar geometry.
		const float pixelDepth = SharedData::GetScreenDepth(input.Position.z);
		const float depthStep = max(SharedData::GetScreenDepth(fartherRawDepth) - visibleDepth, 0.0);
		const float buriedDepth = max(pixelDepth - visibleDepth - depthStep, 0.0);
		[branch] if (buriedDepth > 0.0)
		{
#		if defined(ILLUMINATION_DIRECT_RECEIVER)
			terrainContact = true;
#		endif
			const float normalBlend = saturate(buriedDepth / TerrainBlending::ObjectNormalBlendDepth);
			const float3 blendedNormal = lerp(worldNormal, float3(0, 0, 1), normalBlend);
			worldNormal = dot(blendedNormal, blendedNormal) > TerrainBlending::MinimumBlendedNormalLengthSquared ? normalize(blendedNormal) : float3(0, 0, 1);
#		if defined(TREE_SNOW_COVERAGE_NORMAL)
			const float3 treeSnowBlendedNormal = lerp(treeSnowCoverageNormal, float3(0, 0, 1), normalBlend);
			treeSnowCoverageNormal = dot(treeSnowBlendedNormal, treeSnowBlendedNormal) > TerrainBlending::MinimumBlendedNormalLengthSquared ? normalize(treeSnowBlendedNormal) : float3(0, 0, 1);
#		endif
#		if defined(PBR_MATO)
			baseWorldNormal = projection.normal = worldNormal;
#		endif
			localShadowPosition *= 1.0 - buriedDepth / pixelDepth;
		}
	}
#	endif

#	if defined(FUR_SHELLS)
	if (input.FurShell > 0.0)
		worldNormal = normalize(worldNormal - viewDirection * (min(dot(worldNormal, viewDirection), 0.0) - 1e-3));
#	endif

#	if defined(MODELSPACENORMALS)
	float3 vertexNormal = worldNormal;
#	endif

	// Landscape waits until its layers are blended: their weights and mips are live before that.
#	if defined(WETNESS_EFFECTS) && (defined(MODELSPACENORMALS) || defined(LANDSCAPE))
	WetnessEffects::WallRainState wetnessRainFlow = EvaluateWallRain(input, vertexNormal, inWorld, nearFactor, wetnessParallaxOffset, eyeIndex);
#	endif

	float3 screenSpaceNormal = normalize(FrameBuffer::WorldToView(worldNormal, false, eyeIndex));
#	if defined(TRUE_PBR)
	// Lighting uses the face-oriented normal. Deferred reflections need it facing the camera.
	if (thinSurfaceNormals)
		screenSpaceNormal = normalize(FrameBuffer::WorldToView(PBR::GetThinSurfaceNormal(worldNormal, viewDirection), false, eyeIndex));
#	endif

#	if defined(CS_HAIR_SHADING)
	float3 Bitangent = normalize(float3(input.TBN0.y, input.TBN1.y, input.TBN2.y));
	float3 hairT = 0;
	const float3 flowDirection = mul(tbn, sampledHairFlow);
	hairT = useHairFlowMap && dot(flowDirection, flowDirection) > EPSILON_LENGTH_SQ ? normalize(flowDirection) : Bitangent;
	hairT = Hair::ReorientTangent(hairT, worldNormal);

	if (SharedData::hairSpecularSettings.Enabled) {
		if (SharedData::hairSpecularSettings.EnableTangentShift && SharedData::hairSpecularSettings.HairMode != 1) {
			float3 shiftedNormal = Hair::ShiftWorldNormal(hairT, worldNormal, 0, uv);
			screenSpaceNormal = normalize(FrameBuffer::WorldToView(shiftedNormal, false, eyeIndex));
		}
	}
#	endif

#	if defined(RAYTRACED_ILLUMINATION) && !defined(TRUE_PBR) && !defined(HAIR) && !defined(FACEGEN) && !defined(FACEGEN_RGB_TINT) && !defined(EYE)
	if (pbrTextures) {
		float3 authoredVertex = input.Color.rgb;
#		if defined(LANDSCAPE)
		if (SharedData::lodBlendingSettings.DisableTerrainVertexColors)
			authoredVertex = 1;
#		endif
		const float3 vertexTint = Color::CompensateConvertedColor(Color::SrgbToLinear(authoredVertex));
		baseColor.rgb = ENABLE_LL ? Color::ApplyLinearSrgbTint(baseColor.rgb, vertexTint) :
		                          Color::LinearToSrgb(Color::SrgbToLinear(baseColor.rgb) * vertexTint);
	}
#	endif

	MaterialProperties material = (MaterialProperties)0;

	material.F0 = 0;
	material.Roughness = 1;
#	if !defined(TRUE_PBR)
	material.AO = 1;
#	endif

#	if defined(TRUE_PBR)
	material.Roughness = clamp(rawRMAOS.x, PBR::Constants::MinRoughness, PBR::Constants::MaxRoughness);
	material.ThinSurfaceSpecularWeight = 1.0f;
	if (isThinSurface) {
		material.ThinSurfaceSpecularWeight = saturate(frontFace ? LightingEffectParams.y : LightingEffectParams.z);
		material.Roughness = clamp(rawRMAOS.x * (frontFace ? 1.0f : LightingEffectParams.w), PBR::Constants::MinRoughness, PBR::Constants::MaxRoughness);
	}
	if (foliageNormals)
		material.Roughness = PBR::FilterFoliageRoughness(material.Roughness, ddx(worldNormal), ddy(worldNormal));
	material.Metallic = saturate(rawRMAOS.y);
	material.AO = rawRMAOS.z;

	// Apply vertex color to base color so PBR metals use it. On LANDSCAPE,
	// honor DisableTerrainVertexColors (as the non-PBR path does) by
	// neutralizing the source color so terrain vertex colors don't tint PBR;
	// a white source yields VertexAO == 1, i.e. no AO darkening either.
	float3 pbrVertexColorSrc = input.Color.xyz;
#		if defined(LANDSCAPE)
	if (SharedData::lodBlendingSettings.DisableTerrainVertexColors)
		pbrVertexColorSrc = 1;
#		endif
	float3 pbrVertexColor = GetPBRVertexColor(pbrVertexColorSrc);

	baseColor.xyz = TintPBRMaterial(baseColor.xyz, pbrVertexColor);
	material.F0 = lerp(rawRMAOS.w, baseColor.xyz, material.Metallic);
	baseColor.xyz = Color::LinearToPBRMaterial(baseColor.xyz);

	material.Noise = screenNoise;
#		if defined(GLINT) && !defined(SNOW_COVER)
	PBR::PrepareGlints(material, glintParameters, screenNoise, Stereo::EyeStableNoiseCoord(input.Position.xy, SharedData::BufferDim.xy), uvOriginal, uvOriginal_ddx, uvOriginal_ddy);
#		else
	// Snow can change the glint parameters, so with it the glint cache is built after the snow pass.
	material.GlintScreenSpaceScale = max(1, glintParameters.x);
#			if defined(SNOW_COVER_GLINT)
	material.GlintLogMicrofacetDensity = SnowCover::DisabledGlintDensity;
#			else
	material.GlintLogMicrofacetDensity = clamp(PBR::Constants::MaxGlintDensity - glintParameters.y, PBR::Constants::MinGlintDensity, PBR::Constants::MaxGlintDensity);
#			endif
	material.GlintMicrofacetRoughness = clamp(glintParameters.z, PBR::Constants::MinGlintRoughness, PBR::Constants::MaxGlintRoughness);
	material.GlintDensityRandomization = clamp(glintParameters.w, PBR::Constants::MinGlintDensityRandomization, PBR::Constants::MaxGlintDensityRandomization);
#		endif

	baseColor.xyz *= 1 - material.Metallic;

	material.BaseColor = baseColor.xyz;

	float3 coatWorldNormal = worldNormal;

#		if !defined(LANDSCAPE) && !defined(LODLANDSCAPE)
	[branch] if ((PBRFlags & PBR::Flags::Subsurface) != 0)
	{
		material.SubsurfaceColor = PBRParams2.xyz;
		material.Thickness = PBRParams2.w;
		material.SubsurfaceBalance = LightingEffectParams.x;
		[branch] if ((PBRFlags & PBR::Flags::HasFeatureTexture0) != 0)
		{
			float4 sampledSubsurfaceProperties = TexRimSoftLightWorldMapOverlaySampler.Sample(SampRimSoftLightWorldMapOverlaySampler, uv);

			// If LL is off, Diffuse returns sRGB
			material.SubsurfaceColor *= Color::Diffuse(sampledSubsurfaceProperties.xyz);

			if (!SharedData::linearLightingSettings.enableLinearLighting) {
				material.SubsurfaceColor = Color::LinearToSrgb(
					Color::SrgbToLinear(material.SubsurfaceColor) * pbrVertexColor);
			} else {
				material.SubsurfaceColor = Color::ApplyLinearSrgbTint(material.SubsurfaceColor, pbrVertexColor);
			}

			material.Thickness *= sampledSubsurfaceProperties.w;
		}
		else if (isThinSurface)
			material.SubsurfaceColor *= material.BaseColor;
		material.Thickness = lerp(material.Thickness, 1, projectedMaterialWeight);
	}
	else if ((PBRFlags & PBR::Flags::TwoLayer) != 0)
	{
		material.CoatColor = sampledCoatColor.xyz;
		material.CoatStrength = sampledCoatColor.w;
		material.CoatRoughness = MultiLayerParallaxData.x;
		material.CoatF0 = MultiLayerParallaxData.y;

		float2 coatUv = uv;
		[branch] if ((PBRFlags & PBR::Flags::InterlayerParallax) != 0)
		{
			coatUv = uvOriginal;
		}
		[branch] if ((PBRFlags & PBR::Flags::HasFeatureTexture1) != 0)
		{
			float4 sampledCoatProperties = TexBackLightSampler.Sample(SampBackLightSampler, coatUv);
			material.CoatRoughness *= sampledCoatProperties.w;
#			if defined(SKINNED) || !defined(MODELSPACENORMALS)
			[branch] if ((PBRFlags & PBR::Flags::CoatNormal) != 0)
			{
				coatWorldNormal = normalize(mul(tbn, TransformNormal(sampledCoatProperties.xyz)));
			}
#			endif
		}
		material.CoatStrength = lerp(material.CoatStrength, 0, projectedMaterialWeight);
	}

	[branch] if ((PBRFlags & PBR::Flags::Fuzz) != 0)
	{
		material.FuzzColor = Color::GamutTransform(MultiLayerParallaxData.xyz);
		material.FuzzWeight = MultiLayerParallaxData.w;
		material.FuzzRoughness = MaterialObjectRGBScale.w;
		[branch] if ((PBRFlags & PBR::Flags::HasFeatureTexture1) != 0)
		{
			float4 sampledFuzzProperties = TexBackLightSampler.Sample(SampBackLightSampler, uv);
			material.FuzzColor *= Color::Diffuse(sampledFuzzProperties.xyz);
			material.FuzzWeight *= sampledFuzzProperties.w;
		}
		[branch] if ((PBRFlags & PBR::Flags::HasFuzzRoughnessTexture) != 0)
		{
			material.FuzzRoughness = TexParallaxSampler.Sample(SampParallaxSampler, uv).g;
		}
		material.FuzzWeight = lerp(material.FuzzWeight, 0, projectedMaterialWeight);
	}
#		endif
#	else
	material.BaseColor = baseColor.xyz;
	const bool hasSpecular = HasSpecular();
	material.Shininess = hasSpecular ? shininess : 0;
	material.Glossiness = hasSpecular ? glossiness : 0;
#		if defined(EM_LOD_TERRAIN)
	// shortcut: loaded land's specular colour is taken as white (the landscape material's); bake it if a land material differs.
	material.SpecularColor = 1.0;
	// PBR pages: GetIndirectLobeWeights runs EnvBRDF where F0 > 0, and the G-buffer gloss is 1 - roughness, so
	// image-based and deferred reflections follow the page like TruePBR land (min roughness: PBR::Constants).
	const float3 lodPbrF0 = lerp(lodPbrRmaos.w, baseColor.xyz, lodPbrRmaos.y);
	const float lodPbrRoughness = clamp(lodPbrRmaos.x, 0.04, 1.0);
	material.AO = lerp(1.0, lodPbrRmaos.z, lodPbrWeight);
#		else
	material.SpecularColor = hasSpecular ? SpecularColor.xyz : 0;
#		endif
	material.rimSoftLightColor = rimSoftLightColor.xyz;
	material.backLightColor = backLightColor.xyz;

#		if defined(VANILLA_FRESNEL)
	const bool enableVanillaFresnel = SharedData::vanillaFresnelSettings.Enable;
	const bool isEyeMaterial = (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::IsEye) != 0;
	material.F0 = enableVanillaFresnel ? SharedData::vanillaFresnelSettings.MinF0 : 0.0;
	if (hasSpecular && enableVanillaFresnel && !isEyeMaterial) {
		material.F0 = saturate(glossiness * material.SpecularColor / Math::PI);
		float roughnessFromSpecular = (1.0 - glossiness) * (1.0 - glossiness);
		float roughnessFromShininess = ShininessToRoughness(material.Shininess);
		material.Roughness = lerp(roughnessFromShininess, roughnessFromSpecular, SharedData::vanillaFresnelSettings.SpecularRoughnessBlend * (1.0 - glossiness));
	}
	if (enableVanillaFresnel && isEyeMaterial && SharedData::vanillaFresnelSettings.EnableEyeSpecialHandling) {
		material.F0 = 0.027;
		material.Roughness = 0.1;
	}
	material.F0 = max((enableVanillaFresnel ? SharedData::vanillaFresnelSettings.MinF0 : 0.0), material.F0 * SharedData::vanillaFresnelSettings.BaseF0Multiplier);
	const float3 baseF0 = material.F0;
#		endif  // VANILLA_FRESNEL
#		if defined(RAYTRACED_ILLUMINATION) && defined(DEFERRED)
#			if defined(VANILLA_FRESNEL)
	if (!enableVanillaFresnel)
#			endif
	{
		const float minimumRoughness = 0.045f;
		material.F0 = RaytracedIllumination::LegacyF0(material.SpecularColor, material.Glossiness);
		material.Roughness = clamp(ShininessToRoughness(material.Shininess), minimumRoughness, 1.0f);
	}
#		endif
#		if defined(EM_LOD_TERRAIN)
	material.F0 = lerp(material.F0, lodPbrF0, lodPbrWeight);
	material.Roughness = lerp(material.Roughness, lodPbrRoughness, lodPbrWeight);
#		endif
#	endif  // TRUE_PBR

#	if defined(CS_SKIN_SHADING)
	if (skinEnabled) {
		const float extraRoughness = BRDF::F_Schlick(0.04f, saturate(dot(worldNormal.xyz, viewDirection))).x * skinData.fuzzParams.w;
		material.Roughness = saturate(skinData.skinParams.x - skinData.skinParams.z * material.Glossiness);
		material.RoughnessSecondary = skinData.skinParams.y;
		if (hasSkinExtra) {
			material.Roughness = skinRoughness * skinData.physicalParams.x;
			material.RoughnessSecondary = skinRoughness * skinData.physicalParams.y;
		}
		material.Roughness = clamp(material.Roughness + extraRoughness, 0.02f, 1.0f);
		material.RoughnessSecondary = clamp(material.RoughnessSecondary + extraRoughness, 0.02f, 1.0f);
		material.SecondarySpecIntensity = skinData.skinParams2.x;
		material.Thickness = 1.0f - saturate(skinsk.x);
		material.F0 = hasSkinExtra ? 0.08f * skinSpecular * skinData.physicalParams.z : skinData.skinParams2.zzz;
		material.AO = saturate(skinAO);
		material.Curvature = Skin::CalculateCurvature(worldNormal.xyz);
		material.FuzzWeight = skinData.fuzzParams.x * skinFuzzMask;
		material.FuzzRoughness = skinData.fuzzParams.y;
		material.FuzzColor = skinData.fuzzParams.zzz;
	}
#	endif  // CS_SKIN

#	if defined(SKIN)
	material.BaseColor = max(material.BaseColor, EPSILON_SKIN_ALBEDO);
#	endif

#	if defined(CS_HAIR_SHADING)
	if (SharedData::hairSpecularSettings.Enabled) {
		material.Shininess = SharedData::hairSpecularSettings.HairGlossiness;
		material.F0 = Hair::HairF0();
		if (SharedData::hairSpecularSettings.HairMode == 1) {
			material.Roughness = 1;
		} else {
			material.Roughness = ShininessToRoughness(material.Shininess * 0.75);
		}
	}
#	endif

	bool dynamicCubemap = false;

#	if defined(ENVMAP) || defined(MULTI_LAYER_PARALLAX) || defined(EYE)
	float envMask = EnvmapData.x * MaterialData.x;

#		if defined(PBR_MATO)
	float3 envNormal = baseWorldNormal;
#		else
	float3 envNormal = worldNormal;
#		endif
	float viewNormalAngle = dot(envNormal, viewDirection);
	float3 envSamplingPoint = (viewNormalAngle * 2) * envNormal - viewDirection;

	if (envMask > 0.0) {
		if (EnvmapData.y) {
			envMask *= envMaskBase;
		} else {
			envMask *= glossiness;
		}
	}

	float3 envColor = 0.0;

	if (envMask > 0.0) {
#		if defined(DYNAMIC_CUBEMAPS) || (defined(RAYTRACED_ILLUMINATION) && defined(DEFERRED))
		uint2 envSize;
		TexEnvSampler.GetDimensions(envSize.x, envSize.y);

#			if defined(EMAT) && !defined(VANILLA_FRESNEL)
		if (envSize.x == 1 && envSize.y == 1 || complexMaterial) {
#			elif defined(VANILLA_FRESNEL)
		bool vfStartDynamicCubemapTest = (enableVanillaFresnel && SharedData::vanillaFresnelSettings.EnableDynamicCubemapsConversion);
#				if defined(EMAT)
		vfStartDynamicCubemapTest = complexMaterial || vfStartDynamicCubemapTest;
#				endif
		if (vfStartDynamicCubemapTest || (envSize.x == 1 && envSize.y == 1)) {
#			else
		if (envSize.x == 1 && envSize.y == 1) {
#			endif

			dynamicCubemap = true;

#			if defined(EMAT)
			if (!complexMaterial)
#			endif
			{
				// Dynamic Cubemap Creator sets this value to black, if it is anything but black it is wrong
				float3 envColorTest = TexEnvSampler.SampleLevel(SampEnvSampler, float3(0.0, 1.0, 0.0), 15).xyz;
				dynamicCubemap = all(envColorTest == 0.0);
			}

#			if defined(CREATOR)
			if (SharedData::cubemapCreatorSettings.Enabled) {
				dynamicCubemap = true;
			}
#			endif

#			if defined(VANILLA_FRESNEL)
			dynamicCubemap = dynamicCubemap || (SharedData::vanillaFresnelSettings.EnableDynamicCubemapsConversion && enableVanillaFresnel);
			const float originRoughness = material.Roughness;
#			endif

			if (dynamicCubemap) {
				float4 envColorBase = TexEnvSampler.SampleLevel(SampEnvSampler, float3(1.0, 0.0, 0.0), 15);
				bool usingDynamicCubemap = envColorBase.a < 1.0;

				if (usingDynamicCubemap) {
					material.F0 = Color::CompensateConvertedColor(Color::SkyrimGammaToLinear(envColorBase.rgb));
					material.Roughness = envColorBase.a;
				} else {
#			if defined(VANILLA_FRESNEL)
					if (enableVanillaFresnel)
						material.F0 = saturate(Color::CompensateConvertedColor(Color::SkyrimGammaToLinear(envColorBase.rgb)) * Math::PI * SharedData::vanillaFresnelSettings.CubemapToF0Multiplier);
					else
#			endif
					{
						material.F0 = 1.0;
						material.Roughness = 1.0 / 8.0;
					}
				}

#			if defined(CREATOR)
				if (SharedData::cubemapCreatorSettings.Enabled) {
					material.F0 = Color::GamutTransform(Color::CompensateConvertedColor(Color::SrgbToLinear(SharedData::cubemapCreatorSettings.CubemapColor.rgb)));
					material.Roughness = SharedData::cubemapCreatorSettings.CubemapColor.a;
				}
#			endif

#			if defined(EMAT)
				float complexMaterialRoughness = 1.0 - complexMaterialColor.y;
				material.Roughness = lerp(material.Roughness, complexMaterialRoughness, complexMaterial);
				material.F0 = lerp(material.F0, complexSpecular, complexMaterial);
#				if defined(DETAIL_MAPS) && !defined(MODELSPACENORMALS) && !defined(LANDSCAPE) && !defined(FUR_SHELLS)
				material.Roughness = saturate(material.Roughness + detailSample.Roughness * complexMaterial);
#				endif
#			endif

				envMask = saturate(envMask);
#			if defined(VANILLA_FRESNEL)
				if (enableVanillaFresnel) {
					material.F0 = max(lerp(HasSpecular() ? baseF0 : 0, material.F0, envMask), SharedData::vanillaFresnelSettings.MinF0);
#				if defined(EMAT)
					if (!complexMaterial) {
#				endif
						material.Roughness = lerp(originRoughness, material.Roughness, envMask);
						if (!isEyeMaterial && !usingDynamicCubemap) {
							material.F0 = saturate(material.F0 + envMask * material.BaseColor);
							material.BaseColor = lerp(material.BaseColor, 0, envMask);
						}
#				if defined(EMAT)
					}
#				endif
				}
#			endif
			}
		}
#		endif

#		if defined(VANILLA_FRESNEL) && !defined(TRUE_PBR)
		if (enableVanillaFresnel) {
			if (isEyeMaterial && SharedData::vanillaFresnelSettings.EnableEyeSpecialHandling) {
				material.F0 = 0.027;
				material.Roughness = 0.1;
			}
			material.Roughness = clamp(material.Roughness * SharedData::vanillaFresnelSettings.RoughnessMultiplier, 0.04, 1.0);
		}
#		endif

		if (!dynamicCubemap) {
#		if defined(RAYTRACED_ILLUMINATION) && defined(DEFERRED)
#			if !defined(TRUE_PBR)
#				if defined(EYE)
			const float eyeF0 = 0.08f;
			const float eyeRoughness = 0.1f;
#					if defined(VANILLA_FRESNEL)
			if (!enableVanillaFresnel || !SharedData::vanillaFresnelSettings.EnableEyeSpecialHandling)
#					endif
				material.F0 = saturate(eyeF0 * envMask);
			material.Roughness = eyeRoughness;
#				else
			float environmentF0 = 1.0f;
#					if defined(VANILLA_FRESNEL)
			if (enableVanillaFresnel)
				environmentF0 = saturate(SharedData::vanillaFresnelSettings.CubemapToF0Multiplier);
#					endif
			material.F0 = lerp(material.F0, environmentF0, saturate(envMask));
			const float defaultEnvironmentRoughness = 1.0f / 8.0f;
			if (!hasSpecular)
				material.Roughness = defaultEnvironmentRoughness;
#				endif
#			endif
#		else
			float3 envColorBase = Color::CompensateConvertedColor(Color::SkyrimGammaToLinear(TexEnvSampler.Sample(SampEnvSampler, envSamplingPoint).xyz));
			envColor = envColorBase.xyz * envMask;
#		endif
		}
	}

#	endif  // defined (ENVMAP) || defined (MULTI_LAYER_PARALLAX) || defined(EYE)

	float porosity = 1.0;

#	if defined(SKYLIGHTING)
#		if defined(VR)
	float3 positionMSSkylight = input.WorldPosition.xyz + FrameBuffer::CameraPosAdjust[eyeIndex].xyz - FrameBuffer::CameraPosAdjust[0].xyz;
#		else
	float3 positionMSSkylight = input.WorldPosition.xyz;
#		endif
#		if defined(SKYLIGHTING_SHADOW_VIS)
	float skylightingShadowVisibility = 1.0;
#		endif
#		if defined(DEFERRED)
#			if defined(SKYLIGHTING_SHADOW_VIS)
	// One probe pass serves both lookups when the height clamp leaves the position unchanged.
	const bool skylightingWantsShadowVis = inWorld && UseSkylightingShadowVisibility();
	const float3 positionMSShadowVis = Skylighting::ClampToArrayHeight(positionMSSkylight);
	const bool skylightingShadowVisShared = skylightingWantsShadowVis && positionMSShadowVis.z == positionMSSkylight.z;
	sh2 skylightingSH = Skylighting::Sample(positionMSSkylight, worldNormal, skylightingShadowVisibility, skylightingShadowVisShared);
	[branch] if (skylightingWantsShadowVis && !skylightingShadowVisShared)
		Skylighting::Sample(positionMSShadowVis, worldNormal, skylightingShadowVisibility);
#			else
	sh2 skylightingSH = Skylighting::Sample(positionMSSkylight, worldNormal);
#			endif
#		else
	sh2 skylightingSH = inWorld ? Skylighting::Sample(positionMSSkylight, worldNormal
#			if defined(SKYLIGHTING_SHADOW_VIS)
									  ,
									  skylightingShadowVisibility,
									  false
#			endif
									  ) :
	                              Skylighting::UNIT_SH;
#		endif
#		if defined(SKYLIGHTING_SHADOW_VIS) && !defined(DEFERRED)
	// Height clamped so shadow visibility stays valid above the volume, unlike the diffuse SH fade
	[branch] if (inWorld && UseSkylightingShadowVisibility())
		Skylighting::Sample(Skylighting::ClampToArrayHeight(positionMSSkylight), worldNormal, skylightingShadowVisibility);
#		endif
	sh2 skylightingSpecularSH = inWorld ? Skylighting::SampleSpecular(skylightingSH, positionMSSkylight) : skylightingSH;
	float skylightingSpecularFadeOut = Skylighting::GetHorizontalFadeOutFactor(positionMSSkylight);
#	endif

	float4 waterData = SharedData::GetWaterData(input.WorldPosition.xyz, eyeIndex);
	float waterHeight = waterData.w;

#	if defined(SNOW_COVER)
	float snowFactor = 0;
#		if defined(LANDSCAPE) && defined(SNOW_DEFORMATION)
	float snowDeformationReveal = 0.0;
#		endif
	[branch] if (applySnow)
	{
#		if defined(SKYLIGHTING)
		float snowSkyVisibility = (inWorld || inReflection) ? SphericalHarmonics::Unproject(skylightingSH, float3(0, 0, 1)) : 0;
		float snowOcclusion = smoothstep(0, SnowCover::SkyVisibilityThreshold, snowSkyVisibility);
#		else
		float snowSkyVisibility = inWorld || inReflection;
		float snowOcclusion = inWorld || inReflection;
#		endif

#		if !defined(TREE_ANIM)
		bool snowBillboard = false;
#		endif
#		if defined(DO_ALPHA_TEST) && defined(LOD_BLENDING) && !defined(TREE_ANIM)  // should only match object lod trees (ultra trees), they have no special define
		float3 snowCardNormal = normalize(cross(ddx(input.WorldPosition.xyz), ddy(input.WorldPosition.xyz)));
		if (HasSoftLighting()) {
			float rx;
			float ry;
			TexColorSampler.GetDimensions(rx, ry);
			snowBillboard = abs(dot(snowCardNormal, vertexNormal)) < 0.5;
			float hasAlpha = 1 - TexColorSampler.SampleLevel(SampColorSampler, uv, 6).a;
			if (snowBillboard || hasAlpha > 0.001) {
				snowOcclusion = 1 - TexColorSampler.Sample(SampColorSampler, uv - float2(0, 2. / ry)).a;
			}
		}
#		endif

		float3 adjustedWorldPos = input.WorldPosition.xyz + FrameBuffer::CameraPosAdjust[eyeIndex].xyz;
#		if defined(TRUE_PBR)
#			if defined(TREE_ANIM)
		float disp = 0;
#			elif defined(LANDSCAPE)
		float disp = sh0;  // GetTerrainHeight is already (raw - 0.5) * HeightScale
#			elif defined(EMAT)
		float disp = snowHeightSampled ? (sh0 - 0.5) * displacementParams.HeightScale : 0;
#			else
	float disp = 0;
#			endif
#		elif defined(LANDSCAPE) && defined(EMAT)
		float disp = sh0;  // GetTerrainHeight is already (raw - 0.5) * HeightScale
#		elif defined(EMAT) && !defined(TREE_ANIM)
		float disp = snowHeightSampled ? (sh0 - 0.5) : 0;
#		else
		float disp = 0;
#		endif
		float3 snowNormal = worldNormal;
#		if defined(TREE_ANIM)
		snowNormal = normalize(snowNormal + float3(0, 0, SnowCover::FoliageNormalBias));
		float3 treeSnowNormal = snowNormal;
#			if defined(TREE_SNOW_COVERAGE_NORMAL)
		snowNormal = normalize(treeSnowCoverageNormal + float3(0, 0, SnowCover::FoliageNormalBias));
#			endif
		if (SharedData::snowCoverSettings.AffectTreeTint && !(Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::NoFoliageTint))
			SnowCover::ApplyFoliageColor(material.BaseColor, SnowCover::GetEnvironmentalMultiplier(adjustedWorldPos));
#		elif defined(DO_ALPHA_TEST)
		const bool snowLODTree = (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::SnowLODTree) != 0;
		float3 treeSnowNormal = snowNormal;
		if (snowLODTree) {
			treeSnowNormal = normalize(snowNormal + float3(0, 0, SnowCover::FoliageNormalBias));
			snowNormal = treeSnowNormal;
			if (SharedData::snowCoverSettings.AffectTreeTint)
				SnowCover::ApplyFoliageColor(material.BaseColor, SnowCover::GetEnvironmentalMultiplier(adjustedWorldPos));
		}
#		endif
#		if defined(DO_ALPHA_TEST) && defined(LOD_BLENDING) && !defined(TREE_ANIM)
		if (snowBillboard)
			snowNormal = normalize(float3(snowCardNormal.xy, abs(snowCardNormal.z) + SnowCover::FoliageNormalBias));
#		endif
#		if defined(LODLANDSCAPE) || defined(LODLANDNOISE)
		snowNormal = normalize(lerp(snowNormal, float3(0, 0, 1), 0.5));
#		endif
		float rooftopLift = 0;
#		if !defined(LANDSCAPE) && !defined(LOD) && !defined(TREE_ANIM) && !defined(LODLANDSCAPE) && !defined(LODLANDNOISE)
		if (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::SnowRooftop)
			rooftopLift = SnowCover::GetRooftopLift(input.ModelPosition.z, snowSkyVisibility);
#		endif
#		if defined(LANDSCAPE) && defined(SNOW_DEFORMATION)
		// Signed override is zero for ordinary non-tessellated landscape.
		snowDeformationReveal = saturate(-snowBlanketBlend);
		const float blanketBlend = snowBlanketBlend;
#		else
		const float blanketBlend = 0.0;
#		endif
#		if defined(TRUE_PBR)
		snowFactor = SnowCover::ApplySnowPBR(material, snowNormal, disp, adjustedWorldPos, snowOcclusion, input.WorldPosition.z - waterHeight, length(viewPosition.xyz), uv - uvOriginal, rooftopLift, blanketBlend);
#		else
		snowFactor = SnowCover::ApplySnow(material, snowNormal, disp, adjustedWorldPos, snowOcclusion, input.WorldPosition.z - waterHeight, length(viewPosition.xyz), uv - uvOriginal, rooftopLift, blanketBlend);
#		endif
		if (snowFactor > 0) {
#		if defined(MODELSPACENORMALS) && !defined(SKINNED)
			float3 sd = FrameBuffer::ViewToWorld(-float3(ddx_fine(snowFactor), ddy_fine(snowFactor), 0), false, eyeIndex);
			worldNormal = normalize(lerp(worldNormal, snowNormal, snowFactor * SnowCover::NormalBlendStrength) + sd);
#		elif defined(TREE_ANIM)
			worldNormal = normalize(lerp(worldNormal, treeSnowNormal, snowFactor * SnowCover::NormalBlendStrength));
#		else
			if (!snowBillboard) {
#			if defined(DO_ALPHA_TEST)
				float3 snowShadingNormal = snowLODTree ? treeSnowNormal : normalize(mul(tbn, snowNormal));
#			else
				float3 snowShadingNormal = normalize(mul(tbn, snowNormal));
#			endif
				worldNormal = normalize(lerp(worldNormal, snowShadingNormal, snowFactor * lerp(SnowCover::NormalBlendStrength, 1.0, saturate(blanketBlend))));
			}
#		endif
		}
#		if defined(PBR_MATO)
		// Snow lies over both layers.
		baseWorldNormal = normalize(lerp(baseWorldNormal, worldNormal, snowFactor));
		projection.weight *= 1.0 - snowFactor;
#		endif
	}
#		if defined(LODLANDNOISE)
	if (snowActive)
		material.BaseColor *= snowFactor + (1 - snowFactor) * lodLandNoiseMultiplier;
#		endif
#	endif  // SNOW_COVER

#	if defined(ILLUMINATION_WINTER)
#		if defined(LANDSCAPE)
	const float paintedSnow = saturate(dot(input.LandBlendWeights1, LandscapeTexture1to4IsSnow) +
									   dot(input.LandBlendWeights2.xy, LandscapeTexture5to6IsSnow.xy));
#		else
	const bool baseSnow = (Permutation::PixelShaderDescriptor & Permutation::LightingFlags::BaseObjectIsSnow) ||
	                      (Permutation::ExtraFeatureDescriptor & kIlluminationSnow);
	const float paintedSnow = baseSnow ? 1.0f : ((Permutation::ExtraFeatureDescriptor & kIlluminationProjectedSnow) ? projectedMaterialWeight : 0.0f);
#		endif
#		if defined(SNOW_COVER)
	const float weatherSnow = saturate(snowFactor);
#		else
	const float weatherSnow = 0.0f;
#		endif
	IlluminationWinter::Apply(material, worldNormal, input.WorldPosition.xyz, eyeIndex, paintedSnow, weatherSnow);
	screenSpaceNormal = normalize(FrameBuffer::WorldToView(worldNormal, false, eyeIndex));
#	endif

#	if defined(LANDSCAPE) && defined(SNOW_DEFORMATION)
	[branch] if (input.LandBlendWeights2.z > 0.0 || authoredSnowCompaction > 0.0)
	{
		float packedSnow = saturate(input.LandBlendWeights2.z);
#		if defined(SNOW_COVER)
		// Do not tint fully exposed base material as compacted snow.
		packedSnow *= 1.0 - snowDeformationReveal;
#		endif
		packedSnow = max(packedSnow, saturate(authoredSnowCompaction));
		material.BaseColor *= lerp(1.0, PackedSnow::AlbedoTint, packedSnow);
		material.Roughness *= lerp(1.0, PackedSnow::RoughnessScale, packedSnow);
#		if !defined(TRUE_PBR)
		material.Shininess *= lerp(1.0, PackedSnow::ShininessScale, packedSnow);
#		endif
	}
	[branch] if (groundCompaction > 0.0)
	{
		float pressedGround = saturate(groundCompaction);
#		if defined(SNOW_COVER)
		// Attenuate the ground response by the snow material already applied above.
		pressedGround *= 1.0 - saturate(snowFactor);
#		endif
		material.BaseColor *= lerp(1.0, PackedSnow::GroundAlbedoScale, pressedGround);
		material.Roughness *= lerp(1.0, PackedSnow::GroundRoughnessScale, pressedGround);
#		if !defined(TRUE_PBR)
		material.Shininess *= lerp(1.0, PackedSnow::GroundShininessScale, pressedGround);
#		endif
	}
#	endif

#	if defined(TRUE_PBR) && defined(GLINT) && defined(SNOW_COVER)
	[branch] if (material.GlintLogMicrofacetDensity > SnowCover::GlintEnableThreshold)
	{
		float glintNoise = Random::R1Modified(float(SharedData::FrameCount), (Random::pcg2d(uint2(Stereo::EyeStableNoiseCoord(input.Position.xy, SharedData::BufferDim.xy))) / 4294967296.0).x);
		Glints::PrecomputeGlints(glintNoise, uvOriginal, uvOriginal_ddx, uvOriginal_ddy, material.GlintScreenSpaceScale, material.GlintCache);
	}
#	endif

	float waterRoughnessSpecular = 1;

#	if defined(WETNESS_EFFECTS)
#		if defined(SKYLIGHTING)
	float wetnessOcclusion = inWorld ? saturate(SphericalHarmonics::Unproject(skylightingSH, float3(0, 0, 1))) : 0.0;
#		else
	float wetnessOcclusion = inWorld;
#		endif
	const bool actorRainSurface = IsActorRainSurface();
#		if defined(CHARACTER_RAIN_SURFACE)
	const bool characterRainSurface = actorRainSurface && SharedData::wetnessEffectsSettings.EnableCharacterRainSpots &&
	                                  (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::IsEye) == 0;
	const bool heldWeapon =
		(Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::IsHeldWeapon) != 0;
	float3 characterDrop = 0.0f;
	float characterRainSkyVisibility = SharedData::InInterior ? 0.0f : wetnessOcclusion;
#			if defined(FUR_SHELLS)
	const bool furDropLayer = input.FurShell <= 0.0 || input.FurShell >= FurShells::TipShell;
#			else
	const bool furDropLayer = true;
#			endif
	const bool evaluateCharacterDrops = characterRainSurface && furDropLayer && inWorld && !SharedData::HideSky &&
	                                    max(SharedData::wetnessEffectsSettings.CharacterImpactIntensity,
											SharedData::wetnessEffectsSettings.CharacterRetainedWetness) > 0.0f &&
	                                    (!heldWeapon || SharedData::wetnessEffectsSettings.EnableWeaponRainDrops);
	[branch] if (evaluateCharacterDrops)
	{
		characterDrop = CharacterRainSpots::Evaluate(input.ModelPosition.xyz,
			input.WorldPosition.xyz, vertexNormal.xyz, characterRainSkyVisibility, heldWeapon, eyeIndex);
	}
	float characterSpotMask = characterDrop.x;
#		endif
	float rainWetnessOverride = -1.0;
	float rainWetnessAdd = 0.0;
	bool enableWetnessRaindrops = true;

#		if defined(HAIR)
	rainWetnessOverride = SharedData::wetnessEffectsSettings.HairWetness * SharedData::wetnessEffectsSettings.Wetness;
#		elif defined(SKIN)
	rainWetnessOverride = 0.0f;
#		endif
#		if defined(CHARACTER_RAIN_SURFACE)
	if (characterRainSurface) {
		rainWetnessOverride = 0.0f;
		enableWetnessRaindrops = !SharedData::wetnessEffectsSettings.EnableCharacterRainSpots;
	}
#		endif

#		if defined(CS_SKIN) && !defined(SKIN)
	if (skinEnabled) {
		float2 dynamicWetness = Skin::GetWetness(input.WorldPosition.z + SharedData::GetWorldEyePosition(eyeIndex).z, worldNormal.xyz);
#			if defined(TRUE_PBR)
		dynamicWetness.x = lerp(dynamicWetness.x, 0.0f, material.Metallic);
#			endif
		float dynamicWetnessValue = clamp(dynamicWetness.x + dynamicWetness.y, 0.f, 2.f);
#			if defined(HAIR)
		dynamicWetnessValue = min(skinData.skinParams2.y + dynamicWetnessValue, 2.0f);
#			endif
		rainWetnessAdd = min(dynamicWetnessValue, 1.f);
	}
#		endif

	bool wetnessSkinned = (Permutation::VertexShaderDescriptor & Permutation::LightingFlags::Skinned) != 0;
#		if defined(DEFERRED)
	float3 wetnessRipplePosition = input.WorldPosition.xyz + FrameBuffer::CameraPosAdjust[eyeIndex].xyz;
#		else
	float3 wetnessRipplePosition = !FrameBuffer::FrameParams.y ? input.ModelPosition.xyz : input.WorldPosition.xyz + FrameBuffer::CameraPosAdjust[eyeIndex].xyz;
#		endif
	if (IsWetnessAttachedToModel())
		wetnessRipplePosition = input.ModelPosition.xyz;
#		if defined(LANDSCAPE) && defined(SNOW_DEFORMATION)
	// The tagged payload replaces model-space z only on raised terrain.
	if (SDHasBurialInterpolants(input.ModelPosition.w))
		wetnessRipplePosition = input.WorldPosition.xyz + FrameBuffer::CameraPosAdjust[eyeIndex].xyz;
#		endif
#		if !(defined(SKIN) && defined(CS_SKIN))
	bool enableWetnessPuddleEffects = !wetnessSkinned && !actorRainSurface;
#		else
	static const bool enableWetnessPuddleEffects = false;
#		endif
	static const bool enableWetnessRainFlowEffects = true;

	float3 wetnessPuddlePosition = input.WorldPosition.xyz + FrameBuffer::CameraPosAdjust[eyeIndex].xyz;
	float3 wetnessBaseNormal = worldNormal.xyz;
#		if defined(CS_SKIN_SHADING)
	if (skinEnabled && skinWetness > 0.0f)
		wetnessBaseNormal = skinWetNormal;
#		endif
	WetnessEffects::SurfaceWetnessState wetnessState = WetnessEffects::GetSurfaceWetnessState(input.WorldPosition.xyz, wetnessRipplePosition, wetnessPuddlePosition, wetnessBaseNormal, vertexNormal.xyz, waterHeight, wetnessOcclusion, nearFactor, rainWetnessOverride, rainWetnessAdd, enableWetnessPuddleEffects, enableWetnessRainFlowEffects, eyeIndex, wetnessRainFlow, parallaxSurfaceHeight, enableWetnessRaindrops);

#		if defined(CS_SKIN_SHADING)
	if (skinEnabled) {
		float wetResponse = saturate(skinData.physicalParams.w * skinWetMask);
		wetnessState.glossinessAlbedo *= wetResponse;
		wetnessState.glossinessSpecular *= wetResponse;
		wetnessState.roughness = WetnessEffects::GetSurfaceWetnessRoughness(wetnessState.glossinessSpecular);
		wetnessState.normal = normalize(lerp(worldNormal.xyz, wetnessState.normal, wetResponse));
	}
	if (skinEnabled && (skinWetness > 0.0f)) {
		wetnessState.glossinessSpecular = saturate(max(wetnessState.glossinessSpecular, skinWetness));
		wetnessState.roughness = WetnessEffects::GetSurfaceWetnessRoughness(wetnessState.glossinessSpecular);
	}
#		endif

	float3 wetnessNormal = wetnessState.normal;
	waterRoughnessSpecular = wetnessState.roughness;

#		if defined(CHARACTER_RAIN_SURFACE)
	float3 characterSpotSurfaceNormal = worldNormal.xyz;
	float characterSpotRoughness = 1.0f;
	float characterCoatIntensity = 0.0f;
	float characterCoatMask = 0.0f;
	float3 characterDropNormal = worldNormal.xyz;
	const float characterRetainedWetness = SharedData::wetnessEffectsSettings.CharacterRetainedWetness;
	[branch] if (characterRainSurface && max(SharedData::wetnessEffectsSettings.CharacterImpactIntensity, characterRetainedWetness) > 0.0f)
	{
		// Keep derivative-based drop normals outside the per-pixel coverage branch.
		float3 characterDropBaseNormal = normalize(lerp(worldNormal.xyz, vertexNormal.xyz,
			CharacterRainSpots::CharacterNormalVertexBlend));
		float configuredRadius = SharedData::wetnessEffectsSettings.CharacterSpotRadius *
		                         (heldWeapon ? CharacterRainSpots::WeaponRadiusScale : 1.0f);
		float characterDropHeight = characterDrop.y * configuredRadius * CharacterRainSpots::DropHeightScale *
		                            SharedData::wetnessEffectsSettings.CharacterSpotNormalStrength;
		characterDropNormal = CharacterRainSpots::CalculateWorldNormalFromHeight(characterDropHeight,
			input.WorldPosition.xyz, characterDropBaseNormal);
		characterSpotRoughness = SharedData::wetnessEffectsSettings.CharacterSpotRoughness;
		characterSpotRoughness = clamp(characterSpotRoughness,
			CharacterRainSpots::MinimumWaterRoughness, CharacterRainSpots::MaximumWaterRoughness);
		characterCoatIntensity = SharedData::wetnessEffectsSettings.CharacterCoatIntensity *
		                         (heldWeapon ? CharacterRainSpots::WeaponCoatIntensityScale : 1.0f);
		float characterSheenMask = heldWeapon && !SharedData::wetnessEffectsSettings.EnableWeaponRainDrops ?
		                               0.0f :
		                               saturate(characterRetainedWetness * SharedData::wetnessEffectsSettings.CharacterWetSheen);
		characterCoatMask = max(characterSpotMask, characterSheenMask);
	}
	// The thin surface film supplies broad gloss while localized drops retain their own normal and absorption.
	[branch] if (characterRainSurface && characterCoatMask > 0.0f && inWorld)
	{
		if (characterSpotMask > 0.0f)
			characterSpotSurfaceNormal = characterDropNormal;
		float spotAbsorption = CharacterRainSpots::SpotAbsorptionStrength *
		                       saturate(max(characterDrop.z,
								   characterDrop.x * CharacterRainSpots::CoverageAbsorptionWeight +
									   characterDrop.y * CharacterRainSpots::HeightAbsorptionWeight));
#			if defined(SKIN)
		spotAbsorption *= CharacterRainSpots::SkinAbsorptionScale;
#			endif
		material.BaseColor *= 1.0f - spotAbsorption;
#			if defined(PBR_MATO)
		projection.material.BaseColor *= 1.0f - spotAbsorption;
#			endif
	}
#		endif
#	endif

#	if defined(SIMPLE_TREE_WETNESS)
	static const float treeWetRoughnessScale = 0.85;
	static const float treeWetMinRoughness = 0.04;
	static const float treeWetAlbedoScale = 0.90;
	const float treeWetness = (inWorld || inReflection) ?
	                              saturate(SharedData::wetnessEffectsSettings.Wetness * SharedData::wetnessEffectsSettings.MaxRainWetness) :
	                              0.0;
	material.Roughness = lerp(material.Roughness, max(material.Roughness * treeWetRoughnessScale, treeWetMinRoughness), treeWetness);
	material.BaseColor *= lerp(1.0, treeWetAlbedoScale, treeWetness);
#		if !defined(TRUE_PBR)
	if (HasSpecular()) {
		static const float treeWetGlossinessIncrease = 0.05;
		static const float treeWetShininessScale = 1.10;
		material.Glossiness = saturate(material.Glossiness + treeWetGlossinessIncrease * treeWetness);
		material.Shininess *= lerp(1.0, treeWetShininessScale, treeWetness);
	}
#		endif
#	endif

#	ifdef SSPP_ACTOR_COATINGS
	float4 actorCoating = 0;
	[branch] if (CoatingEnabled != 0 && CoatingSlot < SSPP_COATING_SURFACES)
	{
		float2 coatingUV = GeneratedCoatingUV(primitive, input.CoatingPosition);
		actorCoating = ApplyActorCoating(coatingUV, SampColorSampler, material, baseColor.xyz);
#		if defined(WETNESS_EFFECTS)
		waterRoughnessSpecular = lerp(waterRoughnessSpecular, 1, actorCoating.x);
#		endif
#		if defined(PBR_MATO)
		projection.weight *= 1.0 - actorCoating.x;
#		endif
	}
#	endif

	float llDirLightMult = SharedData::linearLightingSettings.enableLinearLighting && !SharedData::linearLightingSettings.isDirLightLinear && (inWorld || inReflection) && !SharedData::InInterior ? SharedData::linearLightingSettings.dirLightMult : 1.0f;
	float3 dirLightColor = Color::DirectionalLight(DirLightColor.xyz / max(llDirLightMult, 1e-5), SharedData::linearLightingSettings.isDirLightLinear) * llDirLightMult;

	dirLightColor = SceneSunlight::ApplyAtmosphere(dirLightColor, input.WorldPosition.xyz, eyeIndex, SampColorSampler);

#	if defined(WATER_EFFECTS)
	if (inWorld || inReflection)
		dirLightColor *= WaterEffects::ComputeCaustics(waterData, input.WorldPosition.xyz, eyeIndex);
#	endif

#	if defined(CAPTURE_REFLECTION_RADIANCE)
	const bool captureRadiance = Permutation::IsReflectionRadianceCapture() && ShadowSampling::HasDistantShadows();
	float3 radianceDirLightColor = dirLightColor;
	[branch] if (captureRadiance)
		radianceDirLightColor *= ShadowSampling::GetTerrainCloudShadow(input.WorldPosition.xyz, FrameBuffer::CameraPosAdjust[eyeIndex].xyz, eyeIndex, false);
#	endif

#	if defined(LIGHT_LIMIT_FIX)
	// The first-person pass rebases b12's posAdjust to a viewmodel-local origin,
	// so shadow-space projections reconstruct the world position from the true
	// world eye carried in the strict-light CB instead.
	float3 worldPositionOffset = LightLimitFix::FirstPerson ? LightLimitFix::WorldEyePosition.xyz : FrameBuffer::CameraPosAdjust[eyeIndex].xyz;
#	else
	float3 worldPositionOffset = SharedData::GetWorldEyePosition(eyeIndex);
#	endif

#	if defined(NATIVE_LLF) && defined(LIGHT_LIMIT_FIX)
#		if defined(RAYTRACED_ILLUMINATION) && !defined(DEFERRED)
	// Forward layers can lie in front of the opaque primary hit.
	const bool primaryReceiver = false;
#		else
	const bool primaryReceiver = !LightLimitFix::FirstPerson;
#		endif
	const bool tracedDirectLight = inWorld && !inReflection && DirectLighting::IsActive();
	const bool unshadowedDirectLight = tracedDirectLight && DirectLighting::IsUnshadowed();
#	else
	const bool tracedDirectLight = false;
	const bool unshadowedDirectLight = false;
#	endif
	float4 tracedVisibility = 1.0;
#	if defined(NATIVE_LLF) && defined(LIGHT_LIMIT_FIX)
	const float3 tracedFaceNormal = DirectLighting::FaceNormal(ddx(input.WorldPosition.xyz), ddy(input.WorldPosition.xyz), vertexNormal.xyz);
	uint directOwner = 0;
	float3 receiverVector = input.WorldPosition.xyz;
	float3 tracedSunTint = 1.0;
	[branch] if (tracedDirectLight)
	{
#		if defined(RAYTRACED_ILLUMINATION)
		if (!LightLimitFix::FirstPerson)
			receiverVector -= mul(FrameBuffer::CameraViewInverse[eyeIndex], float4(0, 0, 0, 1)).xyz;
#		endif
		tracedVisibility = DirectLighting::SampleSurface(uint2(input.Position.xy), receiverVector, input.WorldPosition.xyz + worldPositionOffset, !primaryReceiver, tracedSunTint, directOwner);
	}
#	endif

#	if defined(ILLUMINATION_PRIMARY_RECEIVER)
	// A camera ray may intersect an actor in front of the current draw, or miss a moving actor and hit the world.
	const bool knownOpaque = primaryReceiver && !SharedData::FirstPersonView && tracedDirectLight && !unshadowedDirectLight && (directOwner & kDirectKnownPart) != 0 &&
	                         (Permutation::ExtraFeatureDescriptor & kIlluminationOpaqueDraw) != 0 &&
	                         (Permutation::ExtraShaderDescriptor & (Permutation::ExtraFlags::AdditiveLighting | Permutation::ExtraFlags::MenuItem)) == 0;
	const bool actorMatch = ((directOwner & kDirectActorPart) != 0) == ((Permutation::ExtraFeatureDescriptor & kIlluminationActorDraw) != 0);
	const bool actorMismatch = knownOpaque && !actorMatch;
	[branch] if (actorMismatch)
	{
		// The screen sample belongs to the other surface. Evaluate the volume at the raster receiver instead.
		uint volumeOwner;
		tracedVisibility = DirectLighting::SampleSurface(uint2(input.Position.xy), receiverVector, input.WorldPosition.xyz + worldPositionOffset, true, tracedSunTint, volumeOwner);
	}
#	endif
#	if defined(ILLUMINATION_DIRECT_RECEIVER)
	// Match the MRT coverage, including the undisplaced alpha of parallax surfaces.
#		if defined(EMAT) && defined(PARALLAX)
	const float receiverAlpha = TexColorSampler.SampleBias(SampColorSampler, uvOriginal, SharedData::MipBias).w * MaterialData.z * input.Color.w;
#		else
	const float receiverAlpha = baseColor.w * MaterialData.z * input.Color.w;
#		endif
	const uint ownerClass = directOwner & (kDirectPhysicalOwner | kDirectExtendedOwner);
	const bool materialMatch = nativeExtended ? ownerClass == kDirectExtendedOwner :
	                           ownerClass == kDirectPhysicalOwner && (Permutation::ExtraFeatureDescriptor & kIlluminationPhysicalDraw) != 0;
	bool drySurface = waterRoughnessSpecular >= 1.0 && !terrainContact &&
	                  (Permutation::ExtraFeatureDescriptor & (kIlluminationIce | kIlluminationSnow | kIlluminationProjectedSnow | kIlluminationShoreWave)) == 0;
#		if defined(SNOW_COVER)
	drySurface = drySurface && snowFactor == 0;
#		endif
#		if defined(WATER_EFFECTS) || defined(WETNESS_EFFECTS)
	drySurface = drySurface && input.WorldPosition.z >= waterHeight;
#		endif
#		if defined(WETNESS_EFFECTS)
	drySurface = drySurface && wetnessState.glossinessAlbedo == 0 && wetnessState.glossinessSpecular == 0;
#		endif
#		if defined(CHARACTER_RAIN_SURFACE)
	drySurface = drySurface && characterCoatMask == 0;
#		endif
#		if defined(SSPP_ACTOR_COATINGS)
	drySurface = drySurface && actorCoating.x == 0;
#		endif
	const bool nativeOwnsDirect = knownOpaque && actorMatch && materialMatch && drySurface && receiverAlpha >= 1.0 &&
	                              (Permutation::ExtraShaderDescriptor & (Permutation::ExtraFlags::IsEye | Permutation::ExtraFlags::TreeBend)) == 0 &&
	                              ((Permutation::VertexShaderDescriptor >> 24) & 0x3F) != Permutation::LightingTechnique::TreeAnim &&
	                              (Permutation::PixelShaderDescriptor & (Permutation::LightingFlags::BaseObjectIsSnow | Permutation::LightingFlags::AdditionalAlphaMask)) == 0 &&
	                              !HasLightingFlag(Permutation::LightingFlags::SoftLighting | Permutation::LightingFlags::RimLighting | Permutation::LightingFlags::BackLighting);
#	else
	const bool nativeOwnsDirect = false;
#	endif

	// The distant shadow filter takes derivatives, so keep its call uniform across a quad.
#	if defined(LOD_SHADOWS)
	if (inWorld || inReflection)
#	else
	[branch] if (!nativeOwnsDirect && (inWorld || inReflection))
#	endif
		dirLightColor *= ShadowSampling::GetWorldShadow(input.WorldPosition.xyz, worldPositionOffset, eyeIndex, true);

#	if defined(NATIVE_LLF) && defined(LIGHT_LIMIT_FIX)
	float tracedMicroShadows = 0.0;
	[branch] if (tracedDirectLight && !nativeOwnsDirect)
	{
		dirLightColor *= ShadowSampling::HasDirectionalShadows() ? tracedSunTint : DirectLighting::AuthoredFill();
		tracedMicroShadows = DirectLighting::MicroShadowStrength();
	}
#	endif

#	if defined(RAYTRACED_ILLUMINATION) && defined(NATIVE_LLF)
	// Keep traced visibility active so skipping the direct lobes cannot re-enable raster shadows.
	const bool lampsVisible = !nativeOwnsDirect && (!tracedDirectLight || any(tracedVisibility.rgb != 0));
	const bool sunVisible = !nativeOwnsDirect && (!tracedDirectLight || any(dirLightColor != 0));
#	else
	const bool lampsVisible = true;
	const bool sunVisible = true;
#	endif
	float dirLightAngle = dot(worldNormal.xyz, DirLightDirection.xyz);

	float3 refractedDirLightDirection = DirLightDirection;
#	if defined(TRUE_PBR) && !defined(LANDSCAPE) && !defined(LODLANDSCAPE)
	[branch] if ((PBRFlags & PBR::Flags::InterlayerParallax) != 0)
	{
		if (dot(DirLightDirection, coatWorldNormal) > 0)
			refractedDirLightDirection = -refract(-DirLightDirection, coatWorldNormal, eta);
	}
#	endif

	// Interior Sun mapped windows: the sun reaches a receiver only through an open pane
	// rasterized into the window entry map of its cascade.
	float windowVisibility = 1.0;
	const bool hasWindowShadows = SharedData::InInterior && SharedData::HasDirectionalShadows && !tracedDirectLight && WindowShadow::AnyActive();
	if (hasWindowShadows) {
		DirectionalShadowLightData sun = DirectionalShadowLights[0];
		float depth = SharedData::GetScreenDepth(FrameBuffer::GetShadowDepth(input.WorldPosition.xyz, eyeIndex));
		float4 positionAbsWS = float4(input.WorldPosition.xyz + worldPositionOffset, 1);
		windowVisibility = 0.0;
		[branch] if (depth < sun.EndSplitDistances.y)
		{
			uint cascade = uint(depth >= sun.EndSplitDistances.x);
			bool overlap = cascade == 0 && depth > sun.StartSplitDistances.y;
			// In the overlap a cascade without window entries yields to the other one.
			if (overlap && !WindowShadow::Active(0))
				cascade = 1;
			windowVisibility = WindowShadow::ActiveVisibility(cascade, mul(sun.ShadowProj[cascade], positionAbsWS).xyz);
			// Blend over the cascade overlap so the lattice does not jump as the camera moves.
			[branch] if (overlap && cascade == 0 && WindowShadow::Active(1))
			{
				float farVisibility = WindowShadow::Visibility(1, mul(sun.ShadowProj[1], positionAbsWS).xyz);
				float blend = smoothstep(sun.StartSplitDistances.y, sun.EndSplitDistances.x, depth);
				windowVisibility = lerp(windowVisibility, farVisibility, blend);
			}
		}
		else if (depth <= sun.DistantEndSplit)
			windowVisibility = WindowShadow::ActiveVisibility(2, mul(sun.DistantShadowProj, positionAbsWS).xyz);
	}

	// The window weights track which shadow terms still lack windowVisibility: the
	// engine shadowmask already includes it, the VSM and probe terms do not.
	float detailedWindowWeight = windowVisibility;
	float softWindowWeight = windowVisibility;

	float dirSoftShadow = 1.0;
	float dirVSMDetailedShadow = 1.0;

#	if defined(VOLUMETRIC_SHADOWS) && (!defined(DEFERRED) || defined(LOD))
	if (inWorld && !inReflection && !tracedDirectLight && ShadowSampling::HasDirectionalShadows() && windowVisibility > 0)
		dirSoftShadow = ShadowSampling::GetLightingShadow(input.WorldPosition.xyz, eyeIndex, dirVSMDetailedShadow);
#	endif

	float dirDetailedShadow = 1.0;
#	if defined(LOD)
	float nativeContactWeight = ShadowSampling::HasDistantShadows() ? 0.0 : 1.0;
#	else
	float nativeContactWeight = 1.0;
#	endif
#	if defined(TREE_ANIM) && defined(LIGHT_LIMIT_FIX) && defined(DEFERRED)
	float foliageDirectionalShadowScale = 1.0;
#	endif
	float dirTransmissionContactShadow = 1.0;
#	if defined(TRUE_PBR)
	float dirFrontContactShadow = 1.0;
#	endif

	float2 rotation;
	sincos(Math::TAU * screenNoise, rotation.y, rotation.x);
	float2x2 rotationMatrix = float2x2(rotation.x, rotation.y, -rotation.y, rotation.x);
	float3 worldPositionWS = input.WorldPosition.xyz + worldPositionOffset;

	// Engine pre-renders the directional shadow into a screen-space mask at
	// t14. Under LLF this mask can be stale or zeroed, so LLF treats pixels
	// past its cascade data as lit instead of sampling this mask.
#	if !defined(LIGHT_LIMIT_FIX)
	float4 shadowColor = (Permutation::PixelShaderDescriptor & Permutation::LightingFlags::DefShadow) ? TexShadowMaskSampler.Load(int3(input.Position.xy, 0)) : 1.0;
#	endif

#	if defined(LIGHT_LIMIT_FIX) && !defined(LOD)
	// Derivative-based, so taken before the per-pixel window branch.
	const float3 sunShadowNormal = LightLimitFix::GetSunShadowNormal(input.WorldPosition.xyz);
#	endif

	// Use HasDirectionalShadows() (= !IsInterior() || InteriorSun::IsActive) instead of
	// the bare !InInterior gate, so Interior Sun cells reach the LLF cascade + engine-mask
	// sampling path. Without this, interior scenes with active Interior Sun render with
	// zero directional contribution and no sun shadow.
	[branch] if (inWorld && !inReflection && !tracedDirectLight && ShadowSampling::HasDirectionalShadows()
#	if !(defined(TREE_ANIM) && defined(LIGHT_LIMIT_FIX) && defined(DEFERRED))
	             && windowVisibility > 0
#	endif
	)
	{
#	if defined(RAYTRACED_ILLUMINATION) && defined(NATIVE_LLF) && defined(LIGHT_LIMIT_FIX)
		float tracedDirectional;
		[branch] if (primaryReceiver && NativeDirectionalShadow(uint2(input.Position.xy), tracedDirectional))
		{
			dirDetailedShadow = dirSoftShadow = tracedDirectional;
			nativeContactWeight = 0;
		}
		else
		{
#	endif
#	if !defined(LOD)
			// On non-deferred passes, use the cheaper VSM shadows if available
#		if defined(LIGHT_LIMIT_FIX) && (defined(DEFERRED) || !defined(VOLUMETRIC_SHADOWS))
#			if defined(DEFERRED) && (defined(VOLUMETRIC_SHADOWS) || defined(TREE_ANIM))
			float llfDirectionalCoverage = 0.0;
			dirDetailedShadow = LightLimitFix::GetDirectionalShadowWithNormal(input.WorldPosition.xyz, worldPositionWS, sunShadowNormal, rotationMatrix, eyeIndex, llfDirectionalCoverage, nativeContactWeight);
#				if defined(TREE_ANIM)
			foliageDirectionalShadowScale = Foliage::GetDirectionalShadowScale(dirDetailedShadow, llfDirectionalCoverage);
#				endif
#			else
			float llfDirectionalCoverage;
			dirDetailedShadow = LightLimitFix::GetDirectionalShadowWithNormal(input.WorldPosition.xyz, worldPositionWS, sunShadowNormal, rotationMatrix, eyeIndex, llfDirectionalCoverage, nativeContactWeight);
#			endif
#		elif !defined(LIGHT_LIMIT_FIX)
			if (Permutation::PixelShaderDescriptor & Permutation::LightingFlags::ShadowDir) {
				dirDetailedShadow = shadowColor.x;
				if (Permutation::PixelShaderDescriptor & Permutation::LightingFlags::DefShadow)
					detailedWindowWeight = 1.0;
			}
#		endif  // LIGHT_LIMIT_FIX

#		if defined(VOLUMETRIC_SHADOWS)
			float vsmDetailedShadow = 1.0;
			dirSoftShadow = VolumetricShadows::GetVSMShadow2D(input.WorldPosition.xyz, worldPositionWS, eyeIndex, vsmDetailedShadow);
#			if defined(LIGHT_LIMIT_FIX) && defined(DEFERRED)
			dirSoftShadow = lerp(dirSoftShadow, max(dirSoftShadow, dirDetailedShadow), llfDirectionalCoverage);
#			elif !defined(LIGHT_LIMIT_FIX)
			dirSoftShadow = max(dirSoftShadow * windowVisibility, dirDetailedShadow * detailedWindowWeight);
			softWindowWeight = 1.0;
#			else
			dirSoftShadow = max(dirSoftShadow, dirDetailedShadow);
#			endif

#			if !defined(LIGHT_LIMIT_FIX)
			if (!(Permutation::PixelShaderDescriptor & Permutation::LightingFlags::ShadowDir))
				dirDetailedShadow = vsmDetailedShadow;
#			elif !(defined(DEFERRED))
			dirDetailedShadow = vsmDetailedShadow;
#			endif

#		elif !defined(VOLUMETRIC_SHADOWS)
			dirSoftShadow = dirDetailedShadow;
			softWindowWeight = detailedWindowWeight;
#		endif  // VOLUMETRIC_SHADOWS
#	endif
#	if defined(RAYTRACED_ILLUMINATION) && defined(NATIVE_LLF) && defined(LIGHT_LIMIT_FIX)
		}
#	endif
	}
#	if !defined(DEFERRED)
	else
	{
		dirDetailedShadow = dirVSMDetailedShadow;
	}
#	endif
	if (tracedDirectLight && ShadowSampling::HasDirectionalShadows())
		dirDetailedShadow = dirSoftShadow = tracedVisibility.a;

#	if defined(SCREEN_SPACE_SHADOWS) && defined(DEFERRED)
	if (!SharedData::InInterior && !tracedDirectLight) {
#		if defined(TRUE_PBR)
		if (thinSurfaceNormals) {
			float faceLightAngle = dot(thinSurfaceFaceNormal, DirLightDirection);
			float contactShadow = lerp(1.0, ScreenSpaceShadows::GetThinSurfaceScreenSpaceShadow(input.Position.xyz, screenUV, screenNoise, faceLightAngle), nativeContactWeight);
			if (isFoliage) {
				dirDetailedShadow *= contactShadow;
				float2 screenSpaceShadows = lerp(1.0, ScreenSpaceShadows::GetScreenSpaceShadows(input.Position.xyz, screenUV, screenNoise), nativeContactWeight);
				dirTransmissionContactShadow = faceLightAngle >= 0.0 ? screenSpaceShadows.x : screenSpaceShadows.y;
			} else {
				dirFrontContactShadow = contactShadow;
			}
		} else
#		endif
		{
			float2 screenSpaceShadows = lerp(1.0, ScreenSpaceShadows::GetScreenSpaceShadows(input.Position.xyz, screenUV, screenNoise), nativeContactWeight);
			if (dirLightAngle >= 0.0)
				dirDetailedShadow *= screenSpaceShadows.x;
			dirTransmissionContactShadow = dirLightAngle >= 0.0 ? screenSpaceShadows.x : screenSpaceShadows.y;
		}
	}
#	endif  // SCREEN_SPACE_SHADOWS

#	if defined(HAIR) && !defined(DEFERRED)
	if (SharedData::lightLimitFixSettings.SunLitHair != 0 && inWorld && !inReflection && !tracedDirectLight) {
		const int3 gbufferPixel = int3(input.Position.xy, 0);
		if (NeuralRenderingCategory::Decode(TexDeferredMasks2.Load(gbufferPixel).y) == NeuralRenderingCategory::Hair) {
			dirDetailedShadow = TexDeferredMasks.Load(gbufferPixel).y;
			detailedWindowWeight = 1.0;
			dirSoftShadow = max(dirSoftShadow * softWindowWeight, dirDetailedShadow);
			softWindowWeight = 1.0;
		}
	}
#	endif

	float shadowMapDetailedShadow = dirDetailedShadow;

#	if defined(EMAT) && defined(LANDSCAPE)
	// The terrain parallax shadow base height (sh0) is read only by the directional shadow below and by
	// point-light shadows (hasTerrainParallaxShadow), so it is sampled here, once the directional light's
	// visibility is known: back-facing, already shadowed and reflection pixels skip the directional march.
	bool hasTerrainShadowBase = false;
	// No distance fade: the height mip follows the pixel footprint, so distant shadows coarsen with the resolution.
	const bool needsTerrainDirectionalShadow = sunVisible && inWorld && LANDSCAPE_PARALLAX_ENABLED && dirLightAngle > 0.0 && dirDetailedShadow > 0.0 && windowVisibility > 0;
	[branch] if (LANDSCAPE_PARALLAX_ENABLED && SharedData::extendedMaterialSettings.EnableShadows && terrainDirectionalShadowQuality > 0.0 && (needsTerrainDirectionalShadow || (lampsVisible && hasTerrainParallaxShadow)))
	{
		hasTerrainShadowBase = COMPUTE_TERRAIN_SHADOW_BASE(sh0);
	}
#	endif

#	if defined(EMAT) && (defined(SKINNED) || !defined(MODELSPACENORMALS))
	[branch] if (sunVisible && !nativeExtended && inWorld && !unshadowedDirectLight && SharedData::extendedMaterialSettings.EnableShadows && windowVisibility > 0)
	{
		float3 dirLightDirectionTS = mul(refractedDirLightDirection, tbn).xyz;
#		if defined(LANDSCAPE)
		[branch] if (needsTerrainDirectionalShadow && hasTerrainShadowBase)
			dirDetailedShadow *= EVAL_TERRAIN_DIR_SHADOW(sh0, dirLightDirectionTS);
#		elif defined(PARALLAX)
		[branch] if (SharedData::extendedMaterialSettings.EnableParallax)
			dirDetailedShadow *= ExtendedMaterials::GetParallaxSoftShadowMultiplier(uv, mipLevel, dirLightDirectionTS, sh0, TexParallaxSampler, SampParallaxSampler, 0, ExtendedMaterials::HeightSourceMeshParallax, parallaxShadowQuality, screenNoise, displacementParams, applyMeshTV, meshOffset);
#		elif defined(EMAT_ENVMAP)
		[branch] if (complexMaterialParallax)
			dirDetailedShadow *= ExtendedMaterials::GetParallaxSoftShadowMultiplier(uv, mipLevel, dirLightDirectionTS, sh0, TexEnvMaskSampler, SampEnvMaskSampler, 3, ExtendedMaterials::HeightSourceMeshEnvMask, parallaxShadowQuality, screenNoise, displacementParams, applyMeshTV, meshOffset);
#		elif defined(TRUE_PBR) && !defined(LODLANDSCAPE) && !defined(FACEGEN)
		[branch] if (PBRParallax)
			dirDetailedShadow *= ExtendedMaterials::GetParallaxSoftShadowMultiplier(uv, mipLevel, dirLightDirectionTS, sh0, TexParallaxSampler, SampParallaxSampler, 0, ExtendedMaterials::HeightSourceMeshParallax, parallaxShadowQuality, screenNoise, displacementParams, applyMeshTV, meshOffset);
#		endif  // LANDSCAPE
	}
#	endif  // defined(EMAT) && (defined(SKINNED) || !defined(MODELSPACENORMALS))

#	if defined(NATIVE_LLF) && defined(LIGHT_LIMIT_FIX) && !defined(TRUE_PBR) && !defined(MODELSPACENORMALS) && !defined(HAIR) && !defined(TREE_ANIM)
#		define TRACED_NORMAL_SHADOWS
	// A height map already shades these bumps, so the normal map must not shade them again.
	bool heightShadows = false;
#		if defined(EMAT)
	if (SharedData::extendedMaterialSettings.EnableShadows) {
#			if defined(LANDSCAPE)
		heightShadows = hasTerrainShadowBase;
#			elif defined(PARALLAX)
		heightShadows = !nativeExtended && SharedData::extendedMaterialSettings.EnableParallax;
#			elif defined(EMAT_ENVMAP)
		heightShadows = complexMaterialParallax;
#			endif
	}
#		endif
	const float tracedNormalShadows = heightShadows ? 0.0 : tracedMicroShadows;
	if (tracedNormalShadows > 0.0)
		dirDetailedShadow *= DirectLighting::MicroShadow(worldNormal.xyz, vertexNormal.xyz, DirLightDirection, tracedNormalShadows);
#	endif

#	if defined(CS_HAIR_SHADING)
	if (SharedData::hairSpecularSettings.Enabled) {
		vertexNormal.xyz = worldNormal.xyz;
		worldNormal.xyz = hairT;
	}
#	endif

#	if defined(SKYLIGHTING_SHADOW_VIS)
	// Probes are coarse and lagged, so the soft shadow caps them to keep shaded foliage from reading as lit.
	// Volumetric Shadows gives a stable cap; the shadow mask, which flickers on soft-lit surfaces, is only the fallback.
	// Probes never see windows, so each side takes its window weight before the min.
	if (!tracedDirectLight && UseSkylightingShadowVisibility()) {
		dirSoftShadow = min(skylightingShadowVisibility * windowVisibility, dirSoftShadow * softWindowWeight);
		softWindowWeight = 1.0;
	}
#	endif

#	if defined(TRUE_PBR)
	[branch] if (isFoliage && (PBRFlags & PBR::Flags::Subsurface) != 0)
	{
		// Probe sunlight visibility caps canopy transmission.
		float foliageLeakCap = 1.0;
#		if defined(SKYLIGHTING_SHADOW_VIS)
		foliageLeakCap = skylightingShadowVisibility;
#		endif
		dirDetailedShadow = PBR::GetFoliageShadowVisibility(dirDetailedShadow, material.Thickness, foliageLeakCap);
		shadowMapDetailedShadow = PBR::GetFoliageShadowVisibility(shadowMapDetailedShadow, material.Thickness, foliageLeakCap);
		// Once the soft shadow carries the window weight, its leak cap must carry it too.
		float softLeakCap = softWindowWeight < 1.0 ? foliageLeakCap : foliageLeakCap * windowVisibility;
		dirSoftShadow = PBR::GetFoliageShadowVisibility(dirSoftShadow, material.Thickness, softLeakCap);
	}
	dirDetailedShadow *= dirFrontContactShadow;
#	endif

	dirDetailedShadow = min(dirDetailedShadow * detailedWindowWeight, windowVisibility);
	// Filtered moments mix window bars with deeper casters and can leak light through both.
	dirSoftShadow = min(dirSoftShadow * softWindowWeight, hasWindowShadows ? min(shadowMapDetailedShadow * detailedWindowWeight, windowVisibility) : windowVisibility);
	if (unshadowedDirectLight)
		dirDetailedShadow = dirSoftShadow = shadowMapDetailedShadow = 1.0;

	float3 diffuseColor = 0.0.xxx;
	float3 specularColor = 0.0.xxx;
	float3 transmissionColor = 0.0.xxx;

	float3 lightsDiffuseColor = 0.0.xxx;
	float3 coatLightsDiffuseColor = 0.0.xxx;
	float3 lightsSpecularColor = 0.0.xxx;
#	if defined(CHARACTER_RAIN_SURFACE)
	float3 characterRainSpecular = 0.0f;
#	endif

#	if defined(PBR_MATO)
	// Shadows, wetness and the G-buffer share the coverage normal. Each BRDF uses its own normal.
	float3 coverageNormal = worldNormal;
	worldNormal = baseWorldNormal;
#	endif

	// Directional Lighting
	DirectContext dirLightContext;
	DirectLightingOutput dirLightOutput;
	const bool dirLightVisible = sunVisible && (dirDetailedShadow != 0 || dirSoftShadow != 0);
#	if defined(TRUE_PBR)
	dirLightContext = CreateDirectLightingContext(worldNormal.xyz, coatWorldNormal, vertexNormal.xyz, refractedViewDirection, viewDirection, refractedDirLightDirection, DirLightDirection, dirLightColor, dirDetailedShadow, dirSoftShadow);
	dirLightContext.frontTransmissionVisibility = dirFrontContactShadow;
	float directNdotV = dot(dirLightContext.worldNormal, dirLightContext.viewDir);
	if (!isThinSurface)
		material.DirectSpecularEnergyCompensation = BRDF::GGXEnergyCompensation(material.Roughness, PBR::GetDirectSpecularNdotV(directNdotV), material.F0);
	float directFuzzNdotV = clamp(abs(directNdotV), isThinSurface ? 0.0f : EPSILON_DOT_CLAMP, 1.0f);
	material.Fuzz = PBR::CreateFuzzLayer(material, directFuzzNdotV);
	PBR::CacheFuzzLTC(material.Fuzz, dirLightContext.worldNormal, dirLightContext.viewDir, directFuzzNdotV);
	if (thinSurfaceNormals)
		dirLightContext.backTransmissionVisibility = PBR::GetThinSurfaceBackTransmissionVisibility(thinSurfaceFaceNormal, DirLightDirection);
#	else
	dirLightContext = CreateDirectLightingContext(worldNormal.xyz, vertexNormal.xyz, viewDirection, DirLightDirection, dirLightColor, dirDetailedShadow, dirSoftShadow);
#		if defined(CS_SKIN_SHADING)
	if (skinEnabled) {
		float NdotV = saturate(abs(dot(dirLightContext.worldNormal, dirLightContext.viewDir)) + EPSILON_DOT_CLAMP);
		// Approximate the mixed GGX lobe with the roughness used by its visibility term.
		float averageRoughness = lerp(material.Roughness, material.RoughnessSecondary, material.SecondarySpecIntensity);
		material.DirectSpecularEnergyCompensation = BRDF::GGXEnergyCompensation(averageRoughness, NdotV, material.F0);
	}
#		endif
#		if defined(CS_HAIR_SHADING)
#			if defined(RAYTRACED_ILLUMINATION)
	// Use the ray visibility already applied to the light instead of marching the raster depth again.
	dirLightContext.hairShadow = 1.0;
#			else
	if (SharedData::hairSpecularSettings.Enabled && dirLightVisible) {
		float hairShadow = Hair::HairSelfShadow(input.WorldPosition.xyz, DirLightDirection, screenNoise, eyeIndex);
		dirLightContext.hairShadow = hairShadow;
	}
#			endif
#		endif
#	endif
#	if defined(SHARED_VANILLA_GGX)
	// The lamp loop and the sun use the same normalized view, normal and roughness.
	[branch] if (!nativeOwnsDirect && enableVanillaFresnel && SharedData::vanillaFresnelSettings.EnableGGX) {
		const float2 envBRDF = BRDF::EnvBRDF(material.Roughness, saturate(dot(dirLightContext.worldNormal, dirLightContext.viewDir)));
		material.DirectSpecularEnergyCompensation = 1 + material.F0 * (1 / (envBRDF.x + envBRDF.y) - 1);
	}
#	endif
	dirLightContext.lightDisk = LightDisk::DirectionalSource();
	dirLightOutput = (DirectLightingOutput)0;

#	if defined(PBR_MATO)
	[branch] if (projection.weight > 0)
	{
		projection.material.BaseColor = Color::LinearToPBRMaterial(TintPBRMaterial(projection.material.BaseColor, GetPBRVertexColor(projectedVertexColor)));
		projection.material.Roughness = clamp(ProjectedRoughness, PBR::Constants::MinRoughness, PBR::Constants::MaxRoughness);
		projection.material.F0 = ProjectedSpecularLevel.xxx;
		projection.material.AO = 1;

		float ndotv = PBR::GetDirectSpecularNdotV(dot(projection.normal, viewDirection));
		projection.material.DirectSpecularEnergyCompensation = BRDF::GGXEnergyCompensation(projection.material.Roughness, ndotv, projection.material.F0);

#		if defined(GLINT)
		[branch] if (ProjectedGlintEnabled)
			PBR::PrepareGlints(projection.material, ProjectedGlintParameters, screenNoise, Stereo::EyeStableNoiseCoord(input.Position.xy, SharedData::BufferDim.xy), uvOriginal, uvOriginal_ddx, uvOriginal_ddy);
#		endif

#		if defined(WETNESS_EFFECTS)
		projection.wetNormal = wetnessNormal;
		projection.wetRoughness = waterRoughnessSpecular;
		WetnessEffects::ApplySurfaceWetnessAlbedo(projection.material.BaseColor, wetnessState, 1.0);
#		endif
	}

#		if defined(CAPTURE_REFLECTION_RADIANCE)
	ProjectedLayer radianceProjection = projection;
#		endif
	if (dirLightVisible)
		AccumulateProjectedLight(projection, dirLightContext, tbnTr, uvOriginal);

	[branch] if (dirLightVisible && projection.weight < 1)
#	else
	[branch] if (dirLightVisible)
#	endif
	{
		EvaluateLighting(dirLightContext, material,
			tbnTr, uvOriginal, uvOriginal_ddx, uvOriginal_ddy, dirLightOutput);
#	if defined(EM_LOD_TERRAIN) && !defined(TRUE_PBR)
		ApplyLodTerrainLighting(dirLightOutput, dirLightContext, lodPbrF0, lodPbrRoughness, material.AO, lodPbrWeight);
#	endif
		dirLightOutput.transmission *= dirTransmissionContactShadow;
#	if defined(WETNESS_EFFECTS)
		if (waterRoughnessSpecular < 1)
			EvaluateWetnessLighting(wetnessNormal, dirLightContext, waterRoughnessSpecular, dirLightOutput);
#	endif
	}
#	if defined(CHARACTER_RAIN_SURFACE)
	[branch] if (characterCoatMask > 0.0f)
		characterRainSpecular += CharacterRainSpots::EvaluateLighting(characterSpotSurfaceNormal, dirLightContext,
			characterSpotRoughness, characterCoatMask, characterCoatIntensity);
#	endif

#	if defined(CAPTURE_REFLECTION_RADIANCE)
	DirectLightingOutput radianceLightDifference = (DirectLightingOutput)0;
#		if defined(CHARACTER_RAIN_SURFACE)
	float3 radianceRainDifference = 0.0;
#		endif
#		if defined(PBR_MATO)
	float3 radianceProjectedDiffuseDifference = 0.0;
	float3 radianceProjectedSpecularDifference = 0.0;
#		endif
	[branch] if (captureRadiance)
	{
		DirectContext radianceContext = dirLightContext;
		radianceContext.lightColor = radianceDirLightColor;
#		if defined(TRUE_PBR)
		radianceContext.coatLightColor = radianceDirLightColor * ((PBRFlags & PBR::Flags::InterlayerParallax) != 0 ? dirSoftShadow : dirDetailedShadow);
#		endif
		DirectLightingOutput radianceLightOutput = (DirectLightingOutput)0;
#		if defined(PBR_MATO)
		AccumulateProjectedLight(radianceProjection, radianceContext, tbnTr, uvOriginal);
		radianceProjectedDiffuseDifference = radianceProjection.diffuse - projection.diffuse;
		radianceProjectedSpecularDifference = radianceProjection.specular - projection.specular;
		[branch] if (projection.weight < 1)
#		endif
		{
			EvaluateLighting(radianceContext, material, tbnTr, uvOriginal, uvOriginal_ddx, uvOriginal_ddy, radianceLightOutput);
#		if defined(EM_LOD_TERRAIN) && !defined(TRUE_PBR)
			ApplyLodTerrainLighting(radianceLightOutput, radianceContext, lodPbrF0, lodPbrRoughness, material.AO, lodPbrWeight);
#		endif
			radianceLightOutput.transmission *= dirTransmissionContactShadow;
#		if defined(WETNESS_EFFECTS)
			if (waterRoughnessSpecular < 1)
				EvaluateWetnessLighting(wetnessNormal, radianceContext, waterRoughnessSpecular, radianceLightOutput);
#		endif
		}
#		if defined(CHARACTER_RAIN_SURFACE)
		if (characterCoatMask > 0.0f)
			radianceRainDifference = CharacterRainSpots::EvaluateLighting(characterSpotSurfaceNormal, radianceContext,
										 characterSpotRoughness, characterCoatMask, characterCoatIntensity) -
			                         characterRainSpecular;
#		endif
		radianceLightDifference.diffuse = radianceLightOutput.diffuse - dirLightOutput.diffuse;
		radianceLightDifference.specular = radianceLightOutput.specular - dirLightOutput.specular;
		radianceLightDifference.transmission = radianceLightOutput.transmission - dirLightOutput.transmission;
#		if defined(TRUE_PBR)
		radianceLightDifference.coatDiffuse = radianceLightOutput.coatDiffuse - dirLightOutput.coatDiffuse;
#		endif
	}
#	endif

	lightsDiffuseColor += dirLightOutput.diffuse;
	lightsSpecularColor += dirLightOutput.specular;
#	if defined(TRUE_PBR)
	coatLightsDiffuseColor += dirLightOutput.coatDiffuse;
#	endif
#	if defined(TREE_ANIM) && defined(LIGHT_LIMIT_FIX) && defined(DEFERRED)
	dirLightOutput.transmission *= foliageDirectionalShadowScale;
#	endif
	transmissionColor += dirLightOutput.transmission;

#	if !defined(LOD)
#		if !defined(LIGHT_LIMIT_FIX)
	[loop] for (uint lightIndex = 0; lightIndex < numLights; lightIndex++)
	{
		float3 lightDirection = PointLightPosition[eyeIndex * numLights + lightIndex].xyz - input.WorldPosition.xyz;
		float lightDist = length(lightDirection);
		float intensityFactor = saturate(lightDist / PointLightPosition[lightIndex].w);
		if (intensityFactor == 1)
			continue;

		float intensityMultiplier = Color::LegacyLightFalloff(1 - intensityFactor * intensityFactor);
		uint lightFlags = Color::GetVanillaPointLightFlags(lightIndex);
		bool isPointLightLinear = (lightFlags & Color::PointLightFlagLinear) != 0;
		float3 lightColor = Color::PointLight(PointLightColor[lightIndex].xyz, isPointLightLinear, lightFlags) * intensityMultiplier;
		float lightShadow = 1.f;
		if (Permutation::PixelShaderDescriptor & Permutation::LightingFlags::DefShadow) {
			if (lightIndex < numShadowLights) {
				lightShadow *= shadowColor[ShadowLightMaskSelect[lightIndex]];
			}
		}
		if (lightShadow == 0) {
			continue;
		}

		float3 normalizedLightDirection = normalize(lightDirection);

		DirectContext pointLightContext;
		DirectLightingOutput pointLightOutput;
#			if defined(TRUE_PBR)
		{
			float3 refractedLightDirection = normalizedLightDirection;
#				if !defined(LANDSCAPE) && !defined(LODLANDSCAPE)
			[branch] if ((PBRFlags & PBR::Flags::InterlayerParallax) != 0)
			{
				if (dot(normalizedLightDirection, coatWorldNormal) > 0)
					refractedLightDirection = -refract(-normalizedLightDirection, coatWorldNormal, eta);
			}
#				endif
			pointLightContext = CreateDirectLightingContext(worldNormal.xyz, coatWorldNormal, vertexNormal.xyz, refractedViewDirection, viewDirection, refractedLightDirection, normalizedLightDirection, lightColor, lightShadow, lightShadow);
			if (thinSurfaceNormals)
				pointLightContext.backTransmissionVisibility = PBR::GetThinSurfaceBackTransmissionVisibility(thinSurfaceFaceNormal, normalizedLightDirection);
		}
#			else
		pointLightContext = CreateDirectLightingContext(worldNormal.xyz, vertexNormal.xyz, viewDirection, normalizedLightDirection, lightColor, lightShadow, lightShadow);
#				if defined(CS_HAIR_SHADING)
		if (SharedData::hairSpecularSettings.Enabled) {
			float hairShadow = Hair::HairSelfShadow(input.WorldPosition.xyz, normalizedLightDirection, screenNoise, eyeIndex);
			pointLightContext.hairShadow = hairShadow;
		}
#				endif
#			endif

#			if defined(PBR_MATO)
		pointLightOutput = (DirectLightingOutput)0;
		AccumulateProjectedLight(projection, pointLightContext, tbnTr, uvOriginal);

		[branch] if (projection.weight < 1)
#			endif
		{
			EvaluateLighting(pointLightContext, material,
				tbnTr, uvOriginal, uvOriginal_ddx, uvOriginal_ddy, pointLightOutput);
#			if defined(WETNESS_EFFECTS)
			if (waterRoughnessSpecular < 1)
				EvaluateWetnessLighting(wetnessNormal, pointLightContext, waterRoughnessSpecular, pointLightOutput);
#			endif
		}
#			if defined(CHARACTER_RAIN_SURFACE)
		[branch] if (characterCoatMask > 0.0f)
			characterRainSpecular += CharacterRainSpots::EvaluateLighting(characterSpotSurfaceNormal, pointLightContext,
				characterSpotRoughness, characterCoatMask, characterCoatIntensity);
#			endif
		lightsDiffuseColor += pointLightOutput.diffuse;
		lightsSpecularColor += pointLightOutput.specular;
#			if defined(TRUE_PBR)
		coatLightsDiffuseColor += pointLightOutput.coatDiffuse;
#			endif
		transmissionColor += pointLightOutput.transmission;
	}

#		else

	uint numClusteredLights = 0;
	// Traced visibility covers every lamp around the viewmodel, not only the few the engine assigns to it.
	const bool tracedViewmodel = tracedDirectLight && LightLimitFix::FirstPerson;
	const uint strictLightCount = !lampsVisible || tracedViewmodel ? 0 : LightLimitFix::NumStrictLights;
	uint totalLightCount = strictLightCount;
	uint clusterIndex = 0;
	uint lightOffset = 0;
	// Without traced visibility the viewmodel takes StrictLights exclusively --
	// mixing in the grid would re-add lights that walls should block.
#			if defined(NATIVE_LLF)
	[branch] if (lampsVisible && inWorld && (!LightLimitFix::FirstPerson || tracedViewmodel) && LightLimitFix::GetClusterIndex(screenUV, viewPosition.z, input.WorldPosition.xyz, eyeIndex, clusterIndex))
	{
		LightLimitFix::LightGrid clusterGrid = LightLimitFix::GetLightGrid(clusterIndex);
#			else
	[branch] if (inWorld && !LightLimitFix::FirstPerson && LightLimitFix::GetClusterIndex(screenUV, viewPosition.z, clusterIndex))
	{
		LightLimitFix::LightGrid clusterGrid = LightLimitFix::lightGrid[clusterIndex];
#			endif
		numClusteredLights = clusterGrid.lightCount;
		totalLightCount += numClusteredLights;
		lightOffset = clusterGrid.offset;
	}

#			if defined(LLFDEBUG) && !defined(NATIVE_LLF)
	LightLimitFix::LLFDebugInfo llfDebug = LightLimitFix::LLFDebugInfoInit();
#			endif

#			if defined(SCREEN_SPACE_SHADOWS) && defined(DEFERRED)
	const uint2 localContactSize = tracedDirectLight ? 0 : ScreenSpaceShadows::GetLocalContactSize();
	const uint localContactMask = localContactSize.x > 0 ? LightLimitFix::LightFlags::ContactShadow : 0;
	float localContactVisibility = 1.0;
	float3 contactFaceNormal = 0.0;
	[branch] if (localContactSize.x > 0)
	{
		contactFaceNormal = normalize(-cross(ddx(input.WorldPosition.xyz), ddy(input.WorldPosition.xyz)));
#				if !defined(DO_ALPHA_TEST)
		// Leaves shade each other in slivers thinner than the trace can resolve, which shimmers.
		[branch] if (numClusteredLights > 0)
			localContactVisibility = ScreenSpaceShadows::GetLocalContactShadow(input.Position.xy, viewPosition.z, eyeIndex, localContactSize);
#				endif
	}
#			endif

#			if defined(NATIVE_LLF)
#				if defined(RAYTRACED_ILLUMINATION) && defined(DEFERRED) && !defined(TRUE_PBR) && !defined(PBR_MATO) && !defined(TREE_ANIM) && !defined(CS_SKIN_SHADING) && !defined(CS_HAIR_SHADING)
#					define SIMPLE_LAMP_DIFFUSE
	// A zero gloss term removes vanilla specular, but GGX and surface films have their own lobes.
	bool diffuseOnly = material.Glossiness == 0 &&
		!HasLightingFlag(Permutation::LightingFlags::SoftLighting | Permutation::LightingFlags::RimLighting | Permutation::LightingFlags::BackLighting);
#					if defined(VANILLA_FRESNEL)
	diffuseOnly = diffuseOnly && !(enableVanillaFresnel && SharedData::vanillaFresnelSettings.EnableGGX);
#					endif
#					if defined(WETNESS_EFFECTS)
	diffuseOnly = diffuseOnly && waterRoughnessSpecular >= 1;
#					endif
#					if defined(CHARACTER_RAIN_SURFACE)
	diffuseOnly = diffuseOnly && characterCoatMask <= 0;
#					endif
#				endif
	NativeVisibilityContext nativeReceiver = PrepareNativeLightVisibility(uint2(input.Position.xy), totalLightCount > 0 && inWorld && !inReflection && !tracedDirectLight && primaryReceiver);
#			else
	const float3 shadowPositionWS = worldPositionWS + (localShadowPosition - input.WorldPosition.xyz);
#			endif
	[loop] for (uint lightIndex = 0; lightIndex < totalLightCount; lightIndex++)
	{
		LightLimitFix::Light light;
		float lightShadow = 1.0;
		if (lightIndex < strictLightCount) {
			light = LightLimitFix::StrictLights[lightIndex];
		} else {
#			if defined(NATIVE_LLF)
			uint clusteredLightIndex = LightLimitFix::GetLightIndex(lightOffset + (lightIndex - strictLightCount));
			light = LightLimitFix::LoadClusterLight(clusteredLightIndex, eyeIndex);
#			else
			uint clusteredLightIndex = LightLimitFix::lightList[lightOffset + (lightIndex - strictLightCount)];
			light = LightLimitFix::lights[clusteredLightIndex];
#			endif

			if (LightLimitFix::IsLightIgnored(light))
				continue;
#			if defined(SCREEN_SPACE_SHADOWS) && defined(DEFERRED)
			if (light.lightFlags & localContactMask)
				lightShadow = localContactVisibility;
#			endif
		}

#			if defined(RAYTRACED_ILLUMINATION) && defined(NATIVE_LLF)
		if (light.fade == 0 || !any(light.color.xyz))
			continue;
#			endif
		float3 lightDirection = light.positionWS[eyeIndex].xyz - input.WorldPosition.xyz;
		float lightDist = length(lightDirection);

#			if defined(NATIVE_LLF)
		float intensityMultiplier = LightLimitFix::GetAttenuation(lightDist, light, lightDirection);
#			else
		float intensityMultiplier = LightLimitFix::GetAttenuation(lightDist, light);
#			endif
		if (intensityMultiplier < 1e-5)
			continue;

		const bool isPointLightLinear = light.lightFlags & LightLimitFix::LightFlags::Linear;
		float3 lightColor = Color::PointLight(light.color.xyz, isPointLightLinear, light.lightFlags) * intensityMultiplier * light.fade * tracedVisibility.rgb;
		float3 normalizedLightDirection = normalize(lightDirection);

#			if defined(SKYLIGHTING)
		if (light.lightFlags & LightLimitFix::LightFlags::Lightning)
			lightColor *= Skylighting::EvaluateDiffuse(skylightingSH, normalizedLightDirection, Skylighting::GetFadeOutFactor(positionMSSkylight));
#			endif

		float shadowComponent = 1.0;
		bool shadowCoverage = false;
		[branch] if (inWorld && !inReflection && !tracedDirectLight) {
#			if defined(NATIVE_LLF)
			float nativeVisibility;
			if (NativeLightVisibility(light.nativeShadow, nativeReceiver, nativeVisibility)) {
				shadowComponent = lerp(1.0f, nativeVisibility, NativeSurfaceShadowStrength(lightDist, light.radius));
				shadowCoverage = true;
				lightShadow *= shadowComponent;
			}
#			else
			[branch] if (light.lightFlags & LightLimitFix::LightFlags::Shadow)
			{
				shadowComponent = LightLimitFix::GetShadowLightShadow(light.shadowMapIndex, shadowPositionWS, rotationMatrix, 8u, sqrt(light.sizeBias), shadowCoverage);
				lightShadow *= shadowComponent;
			}
#			endif
		}
#			if defined(LLFDEBUG) && !defined(NATIVE_LLF)
		uint llfShadowType = (light.lightFlags & LightLimitFix::LightFlags::Shadow &&
								 light.shadowMapIndex < SharedData::lightLimitFixSettings.ShadowMapSlots) ?
		                         (uint)LightLimitFix::Shadows[light.shadowMapIndex].ShadowLightParam.x :
		                         0;
		LightLimitFix::LLFDebugAccumulate(llfDebug, light, shadowComponent, shadowCoverage, llfShadowType);
#			endif

		if (lightShadow == 0) {
			continue;
		}

		float lightAngle = dot(worldNormal.xyz, normalizedLightDirection.xyz);

		float3 refractedLightDirection = normalizedLightDirection;
#			if defined(TRUE_PBR) && !defined(LANDSCAPE) && !defined(LODLANDSCAPE)
		[branch] if ((PBRFlags & PBR::Flags::InterlayerParallax) != 0)
		{
			if (dot(normalizedLightDirection, coatWorldNormal) > 0)
				refractedLightDirection = -refract(-normalizedLightDirection, coatWorldNormal, eta);
		}
#			endif

		float parallaxShadow = 1;

#			if defined(EMAT) && (defined(SKINNED) || !defined(MODELSPACENORMALS))
		[branch] if (
#				if defined(NATIVE_LLF)
			tracedMicroShadows > 0.0 && any(tracedVisibility.rgb > 0.0) &&
#				endif
			!nativeExtended && SharedData::extendedMaterialSettings.EnableShadows &&
			!(light.lightFlags & LightLimitFix::LightFlags::Simple) &&
			lightAngle > 0.0 &&
			shadowComponent != 0.0)
		{
			float3 lightDirectionTS = normalize(mul(refractedLightDirection, tbn).xyz);
#				if defined(PARALLAX)
			[branch] if (SharedData::extendedMaterialSettings.EnableParallax)
				parallaxShadow = ExtendedMaterials::GetParallaxSoftShadowMultiplier(uv, mipLevel, lightDirectionTS, sh0, TexParallaxSampler, SampParallaxSampler, 0, ExtendedMaterials::HeightSourceMeshParallax, parallaxShadowQuality * ExtendedMaterials::ParallaxPointShadowQualityScale, screenNoise, displacementParams, applyMeshTV, meshOffset);
#				elif defined(LANDSCAPE)
			[branch] if (hasTerrainParallaxShadow)
				parallaxShadow = lerp(ExtendedMaterials::GetParallaxSoftShadowMultiplierTerrain(input, uv, mipLevels, lightDirectionTS, sh0, terrainDirectionalShadowQuality, screenNoise, displacementParams, sharedOffset), 1.0, parallaxFarFade);
#				elif defined(EMAT_ENVMAP)
			[branch] if (complexMaterialParallax)
				parallaxShadow = ExtendedMaterials::GetParallaxSoftShadowMultiplier(uv, mipLevel, lightDirectionTS, sh0, TexEnvMaskSampler, SampEnvMaskSampler, 3, ExtendedMaterials::HeightSourceMeshEnvMask, parallaxShadowQuality * ExtendedMaterials::ParallaxPointShadowQualityScale, screenNoise, displacementParams, applyMeshTV, meshOffset);
#				elif defined(TRUE_PBR) && !defined(LODLANDSCAPE) && !defined(FACEGEN)
			[branch] if (PBRParallax)
				parallaxShadow = ExtendedMaterials::GetParallaxSoftShadowMultiplier(uv, mipLevel, lightDirectionTS, sh0, TexParallaxSampler, SampParallaxSampler, 0, ExtendedMaterials::HeightSourceMeshParallax, parallaxShadowQuality * ExtendedMaterials::ParallaxPointShadowQualityScale, screenNoise, displacementParams, applyMeshTV, meshOffset);
#				endif
		}
#			endif  // defined(EMAT) && (defined(SKINNED) || !defined(MODELSPACENORMALS))

#			if defined(TRACED_NORMAL_SHADOWS)
		if (tracedNormalShadows > 0.0)
			parallaxShadow = DirectLighting::MicroShadow(worldNormal.xyz, vertexNormal.xyz, normalizedLightDirection, tracedNormalShadows);
#			endif

		DirectContext pointLightContext;
		DirectLightingOutput pointLightOutput;
		float pointLightShadow = lightShadow * parallaxShadow;
		// Transmission and other soft light keep pointLightShadow: they are lit from behind.
		float pointLightDetailedShadow = pointLightShadow;
#			if defined(SCREEN_SPACE_SHADOWS) && defined(DEFERRED)
		if (lightIndex >= strictLightCount && (light.lightFlags & localContactMask))
			pointLightDetailedShadow *= ScreenSpaceShadows::GetLocalContactFaceShadow(contactFaceNormal, normalizedLightDirection);
#			endif
#			if defined(NATIVE_LLF) && !defined(MODELSPACENORMALS) && !defined(HAIR) && !defined(TREE_ANIM) && !defined(SOFT_LIGHTING) && !defined(RIM_LIGHTING) && !defined(BACK_LIGHTING)
#				if defined(TRUE_PBR)
		if (tracedDirectLight && !unshadowedDirectLight && !thinSurfaceNormals)
#				else
		if (tracedDirectLight && !unshadowedDirectLight)
#				endif
			pointLightDetailedShadow *= DirectLighting::BumpLimit(worldNormal.xyz, tracedFaceNormal, normalizedLightDirection, tracedVisibility.rgb);
#			endif
#			if defined(SIMPLE_LAMP_DIFFUSE)
		// Local lights have a zero angular disk. Keep the full diffuse fallback without a half vector.
		[branch] if (diffuseOnly) {
			const float cosine = saturate(dot(dirLightContext.worldNormal, normalizedLightDirection));
			lightsDiffuseColor += cosine * (lightColor * pointLightDetailedShadow) * Color::VanillaNormalization();
			continue;
		}
#			endif
#			if defined(TRUE_PBR)
		pointLightContext = CreateDirectLightingContext(worldNormal.xyz, coatWorldNormal, vertexNormal.xyz, refractedViewDirection, viewDirection, refractedLightDirection, normalizedLightDirection, lightColor, pointLightDetailedShadow, pointLightShadow);
		if (thinSurfaceNormals)
			pointLightContext.backTransmissionVisibility = PBR::GetThinSurfaceBackTransmissionVisibility(thinSurfaceFaceNormal, normalizedLightDirection);
#			else
		pointLightContext = CreateDirectLightingContext(worldNormal.xyz, vertexNormal.xyz, viewDirection, normalizedLightDirection, lightColor, pointLightDetailedShadow, pointLightShadow);
#				if defined(CS_HAIR_SHADING)
#					if defined(RAYTRACED_ILLUMINATION)
		pointLightContext.hairShadow = 1.0;
#					else
		if (SharedData::hairSpecularSettings.Enabled) {
			float hairShadow = Hair::HairSelfShadow(input.WorldPosition.xyz, normalizedLightDirection, screenNoise, eyeIndex);
			pointLightContext.hairShadow = hairShadow;
		}
#					endif
#				endif
#			endif

#			if defined(PBR_MATO)
		pointLightOutput = (DirectLightingOutput)0;
		AccumulateProjectedLight(projection, pointLightContext, tbnTr, uvOriginal);

		[branch] if (projection.weight < 1)
#			endif
		{
			EvaluateLighting(pointLightContext, material,
				tbnTr, uvOriginal, uvOriginal_ddx, uvOriginal_ddy, pointLightOutput);
#			if defined(WETNESS_EFFECTS)
			if (waterRoughnessSpecular < 1)
				EvaluateWetnessLighting(wetnessNormal, pointLightContext, waterRoughnessSpecular, pointLightOutput);
#			endif
		}
#			if defined(CHARACTER_RAIN_SURFACE)
		[branch] if (characterCoatMask > 0.0f)
			characterRainSpecular += CharacterRainSpots::EvaluateLighting(characterSpotSurfaceNormal, pointLightContext,
				characterSpotRoughness, characterCoatMask, characterCoatIntensity);
#			endif

		lightsDiffuseColor += pointLightOutput.diffuse;
		lightsSpecularColor += pointLightOutput.specular;
#			if defined(TRUE_PBR)
		coatLightsDiffuseColor += pointLightOutput.coatDiffuse;
#			endif
		transmissionColor += pointLightOutput.transmission;
	}
#		endif
#	endif

	diffuseColor += lightsDiffuseColor;
	specularColor += lightsSpecularColor;

#	if !defined(LANDSCAPE)
	if (Permutation::PixelShaderDescriptor & Permutation::LightingFlags::CharacterLight) {
		float charLightMul = saturate(dot(viewDirection, worldNormal.xyz)) * CharacterLightParams.x + CharacterLightParams.y * saturate(dot(float2(0.164398998, -0.986393988), worldNormal.yz));
		float charLightColor = min(CharacterLightParams.w, max(0, CharacterLightParams.z));
		diffuseColor += (charLightMul * charLightColor).xxx;
	}
#	endif

#	if defined(EYE) && defined(VANILLA_EYE_NORMAL)
	worldNormal.xyz = input.EyeNormal;
#	endif  // EYE

	// sRGB by default, linear if LL on
	float3 emitColor = Color::EmitColor(EmitColor, Permutation::MaterialEmissiveMultiplier);
#	if !defined(LANDSCAPE) && !defined(LODLANDSCAPE)
	bool hasGlowmap = (0x3F & (Permutation::PixelShaderDescriptor >> 24)) == Permutation::LightingTechnique::Glowmap;
#		if defined(TRUE_PBR)
	hasGlowmap = hasGlowmap || ((PBRFlags & PBR::Flags::HasEmissive) != 0);
#		endif
	[branch] if (hasGlowmap)
	{
		// PBR glowmaps are decoded by the sRGB texture view.
		float3 glowColor = Color::Glowmap(TexGlowSampler.Sample(SampGlowSampler, uv).xyz);
		emitColor *= glowColor;

#		if defined(TRUE_PBR)
		float3 emitVertexColor = PBR::ApplyVertexAOStrength(Color::CompensateConvertedColor(Color::SrgbToLinear(input.Color.xyz)), SharedData::truePBRSettings.VertexAOStrength);

		if (ENABLE_LL)
			emitColor = Color::ApplyLinearSrgbTint(emitColor, emitVertexColor);
		else
			emitColor *= Color::LinearToSrgb(emitVertexColor);
#		endif  // TRUE_PBR
		if (!ENABLE_LL)
			emitColor = abs(emitColor);
	}
#	endif

#	if !defined(TRUE_PBR)
	diffuseColor += emitColor.xyz;
#	endif

	IndirectContext indirectContext = (IndirectContext)0;
	IndirectLobeWeights indirectLobeWeights;

#	if defined(MULTI_LAYER_PARALLAX) && !defined(PROJECTED_MLP)
	material.BaseColor = BlendMultilayerParallax(float4(material.BaseColor, baseColor.w), uv, normalColor.xyz, viewDirection, tbn, viewNormalAngle);
#	endif

	float3 ambientNormal = worldNormal.xyz;
#	if defined(TREE_ANIM)
	[branch] if (SharedData::foliageLightingSettings.EnableFoliageAmbientFlip != 0)
		ambientNormal *= dot(ambientNormal, viewDirection) < 0 ? -1 : 1;
#	endif
#	if defined(CS_HAIR_SHADING)
	if (SharedData::hairSpecularSettings.Enabled) {
		if (SharedData::hairSpecularSettings.HairMode == 1)
			ambientNormal = Hair::GetHairFacingNormal(hairT, viewDirection);
		else
			ambientNormal = vertexNormal.xyz;
		screenSpaceNormal = normalize(FrameBuffer::WorldToView(ambientNormal, false, eyeIndex));
	}
#	endif

	float3 directionalAmbientColor = 0;
#	if defined(PBR_MATO)
	[branch] if (projection.weight < 1)
#	endif
		directionalAmbientColor = GetAmbientLighting(ambientNormal, inWorld, inReflection);

#	if defined(LANDSCAPE)
	if (SharedData::lodBlendingSettings.DisableTerrainVertexColors)
		input.Color.xyz = 1;
	else
		input.Color.xyz /= max(max(max(input.Color.x, input.Color.y), input.Color.z), EPSILON_DIVISION);
#	endif

#	if defined(HAIR)
#		if defined(CS_HAIR_SHADING)
	float3 vertexColor = SharedData::hairSpecularSettings.Enabled ? 1 : hairTint * hairVertexColor;
#		else
	float3 vertexColor = lerp(1, Color::AuthoredColor(TintColor.xyz), input.Color.y);
#		endif
	float vertexAO = 1;
#		if defined(SKYLIGHTING)
	float skylightingDiffuse = Skylighting::GetSkylightingDiffuse(skylightingSH, input.WorldPosition.xyz, ambientNormal);
#		endif
#	elif defined(SKYLIGHTING)
	float3 vertexColor = input.Color.xyz;
#		if defined(FACEGEN) || defined(FACEGEN_RGB_TINT) || defined(EYE)
	float vertexAO = 1;
#		else
	float vertexAO = max(max(input.Color.r, input.Color.g), input.Color.b);
#		endif
#		if defined(TRUE_PBR)
	vertexAO = lerp(1, vertexAO, SharedData::truePBRSettings.VertexAOStrength);
	vertexColor = 1;
#		endif
	float skylightingDiffuse = Skylighting::GetSkylightingDiffuse(skylightingSH, input.WorldPosition.xyz, ambientNormal, vertexAO);
#		if defined(TRUE_PBR)
	[branch] if (isFoliage && (PBRFlags & PBR::Flags::Subsurface) != 0)
		skylightingDiffuse = PBR::GetFoliageSkyVisibility(skylightingDiffuse, material.Thickness);
#		endif
#	else
#		if defined(TRUE_PBR)
	float3 vertexColor = 1;
#		else
	float3 vertexColor = Color::AuthoredColor(input.Color.xyz);
#		endif
#		if defined(FACEGEN) || defined(FACEGEN_RGB_TINT) || defined(EYE)
	float vertexAO = 1;
#		elif defined(TRUE_PBR)
	float vertexAO = 1;
#		else
	float vertexAO = max(max(input.Color.r, input.Color.g), input.Color.b);
#		endif
#	endif  // defined (HAIR)
#	if defined(RAYTRACED_ILLUMINATION) && !defined(TRUE_PBR) && !defined(HAIR) && !defined(FACEGEN) && !defined(FACEGEN_RGB_TINT) && !defined(EYE)
	if (pbrTextures)
		vertexColor = 1;
#	endif

#	if defined(IBL)
#		if defined(SKYLIGHTING)
	directionalAmbientColor = SceneAmbient::ApplyIBL(directionalAmbientColor, ambientNormal, skylightingDiffuse, input.WorldPosition.xyz, inWorld, inReflection);
#		else
	directionalAmbientColor = SceneAmbient::ApplyIBL(directionalAmbientColor, ambientNormal, 1.0, input.WorldPosition.xyz, inWorld, inReflection);
#		endif
#	endif

#	if defined(SNOW_COVER) && !defined(MODELSPACENORMALS)
	vertexColor.rgb = snowFactor + (1 - snowFactor) * vertexColor.rgb;
#	endif

	float3 reflectionDiffuseColor = diffuseColor + directionalAmbientColor;

	float2 screenMotionVector = MotionBlur::GetSSMotionVector(input.WorldPosition, input.PreviousWorldPosition, eyeIndex);

#	if defined(WETNESS_EFFECTS)
#		if !(defined(FACEGEN) || defined(FACEGEN_RGB_TINT) || defined(EYE)) || defined(TREE_ANIM)
#			if defined(TRUE_PBR)
#				if !defined(LANDSCAPE)
	[branch] if ((PBRFlags & PBR::Flags::TwoLayer) != 0)
	{
		porosity = 0;
	}
	else
#				endif
	{
		porosity = lerp(porosity, 0.0, saturate(sqrt(material.Metallic)));
	}
#			elif defined(ENVMAP) || defined(MULTI_LAYER_PARALLAX)
	porosity = lerp(porosity, 0.0, saturate(sqrt(envMask)));
#			endif
	WetnessEffects::ApplySurfaceWetnessAlbedo(material.BaseColor, wetnessState, porosity);
#		endif
#	endif

	float4 color = 0;

	indirectContext = CreateIndirectLightingContext(ambientNormal, vertexNormal.xyz, viewDirection);

#	if defined(TRUE_PBR)
	float indirectFuzzNdotV = clamp(abs(dot(indirectContext.worldNormal, indirectContext.viewDir)), isThinSurface ? 0.0f : EPSILON_DOT_CLAMP, 1.0f);
	// Ambient uses its own normal and the unrefracted view, so rebuild the layer only if that changes NdotV.
	[branch] if (indirectFuzzNdotV != directFuzzNdotV)
		material.Fuzz = PBR::CreateFuzzLayer(material, indirectFuzzNdotV);
#	endif

#	if defined(PBR_MATO)
	indirectLobeWeights = (IndirectLobeWeights)0;
	[branch] if (projection.weight < 1)
#	endif
		GetIndirectLobeWeights(indirectLobeWeights, indirectContext, material,
			uvOriginal);

#	if defined(EM_LOD_TERRAIN) && !defined(TRUE_PBR)
	// Ambient occlusion as PBR::GetIndirectLobeWeights applies it; a legacy page's AO is 1, which changes nothing.
	indirectLobeWeights.diffuse *= MultiBounceAO(material.BaseColor, material.AO);
	indirectLobeWeights.specular *= SpecularOcclusion(saturate(dot(indirectContext.worldNormal, indirectContext.viewDir)), material.Roughness * material.Roughness, material.AO);
#	endif

#	if defined(CS_SKIN_SHADING) && defined(SSS) && defined(DEFERRED)
	const float skinDiffuseAO = skinEnabled ? saturate(Skin::DiffuseAO(material)) : 1.0f;
#	endif

#	if defined(WETNESS_EFFECTS)
	float3 wetnessReflectance = 0.0;
#		if defined(DYNAMIC_CUBEMAPS) || (defined(RAYTRACED_ILLUMINATION) && defined(DEFERRED))
	if (waterRoughnessSpecular < 1.0)
		wetnessReflectance = GetWetnessIndirectLobeWeights(indirectLobeWeights, wetnessNormal, waterRoughnessSpecular, indirectContext);
#		endif
#		if defined(CHARACTER_RAIN_SURFACE)
	float3 characterSpotReflectance = 0.0f;
	[branch] if (characterCoatMask > 0.0f)
		characterSpotReflectance = CharacterRainSpots::EvaluateIndirect(characterSpotSurfaceNormal, indirectContext,
			characterSpotRoughness, characterCoatMask, characterCoatIntensity);
	float3 characterRainAmbientColor = directionalAmbientColor;
#		endif
#	endif
#	if defined(ENVMAP) || defined(MULTI_LAYER_PARALLAX) || defined(EYE)
#		if defined(RAYTRACED_ILLUMINATION) && defined(DEFERRED) && !defined(TRUE_PBR)
	// Static cubemap replacement already folded the mask into F0.
	envMask = dynamicCubemap ? envMask : 1.0f;
#		endif
#		if defined(VANILLA_FRESNEL)
	if (!enableVanillaFresnel
#			if defined(MULTI_LAYER_PARALLAX)
	    || EnvmapData.x <= 0.0
#			endif
	)
#		endif
		indirectLobeWeights.specular *= envMask;
#	endif

#	if !defined(TRUE_PBR) && !defined(EM_LOD_TERRAIN)  // LOD land leaves MaterialData at the previous draw's
	if (HasSpecular()) {
		specularColor *= MaterialData.yyy;
#		if defined(CAPTURE_REFLECTION_RADIANCE)
		radianceLightDifference.specular *= MaterialData.yyy;
#		endif
	}
#	endif
#	if defined(CAPTURE_REFLECTION_RADIANCE)
	float3 radianceSpecularColor = specularColor + radianceLightDifference.specular;
#	endif

#	if defined(TRUE_PBR)
	{
		float3 directLightsDiffuseInput = diffuseColor * material.BaseColor;
		[branch] if ((PBRFlags & PBR::Flags::ColoredCoat) != 0)
		{
			directLightsDiffuseInput = lerp(directLightsDiffuseInput, material.CoatColor * coatLightsDiffuseColor, material.CoatStrength);
		}

		color.xyz += directLightsDiffuseInput;
	}

	// Fixes white items in UI for VR
	[branch] if ((PBRFlags & PBR::Flags::HasEmissive) != 0)
	{
		color.xyz += emitColor.xyz;
	}
#	else
	color.xyz += diffuseColor * material.BaseColor;
#	endif

	color.xyz += indirectLobeWeights.diffuse * directionalAmbientColor;
	color.xyz += transmissionColor;

#	if defined(TRUE_PBR)
	float3 transmittedAmbientColor = 0.0f;
	float3 backAmbientColor = 0.0f;
	[unroll] for (uint side = 0; side < 2; ++side)
	{
		float3 transmissionWeight = side == 0 ? indirectLobeWeights.frontTransmission : indirectLobeWeights.backTransmission;
		[branch] if (any(transmissionWeight > 0.0f))
		{
			float3 transmissionNormal = side == 0 ? ambientNormal : -ambientNormal;
			float3 ambientColor = GetAmbientLighting(transmissionNormal, inWorld, inReflection);
			float3 transmittedAmbient = GetThinSurfaceTransmissionLighting(ambientColor, transmissionWeight, transmissionNormal,
				input.WorldPosition.xyz + FrameBuffer::CameraPosAdjust[eyeIndex].xyz - FrameBuffer::CameraPosAdjust[0].xyz, vertexAO, isFoliage ? material.Thickness : 1.0f
#		if defined(IBL)
				,
				SharedData::iblSettings.UseStaticIBL && !inWorld && !inReflection
#		endif
#		if defined(SKYLIGHTING)
				,
				skylightingSH
#		endif
			);
			if (side == 0) {
				color.xyz += transmittedAmbient;
				transmittedAmbientColor = transmittedAmbient;
			} else {
				backAmbientColor = transmittedAmbient;
			}
		}
	}
#	endif

	color.xyz *= vertexColor;
#	if defined(CAPTURE_REFLECTION_RADIANCE)
	float3 radianceDiffuseDifference = radianceLightDifference.diffuse * material.BaseColor;
#		if defined(TRUE_PBR)
	if ((PBRFlags & PBR::Flags::ColoredCoat) != 0)
		radianceDiffuseDifference = lerp(radianceDiffuseDifference, material.CoatColor * radianceLightDifference.coatDiffuse, material.CoatStrength);
#		endif
	float3 radianceColor = color.xyz + (radianceDiffuseDifference + radianceLightDifference.transmission) * vertexColor;
#	endif

	diffuseColor = reflectionDiffuseColor;

#	if (defined(ENVMAP) || defined(MULTI_LAYER_PARALLAX) || defined(EYE))
#		if defined(DYNAMIC_CUBEMAPS)
	if (!dynamicCubemap)
#		endif
#		if defined(VANILLA_FRESNEL)
		if (!(enableVanillaFresnel && SharedData::vanillaFresnelSettings.EnableDynamicCubemapsConversion))
#		endif
		{
			specularColor += envColor * Color::IrradianceToLinear(diffuseColor);
#		if defined(CAPTURE_REFLECTION_RADIANCE)
			radianceSpecularColor += envColor * Color::IrradianceToLinear(diffuseColor + radianceLightDifference.diffuse);
#		endif
		}
	indirectLobeWeights.diffuse += envColor;
#	endif

#	if defined(EMAT_ENVMAP)
#		if defined(VANILLA_FRESNEL)
	if (!(enableVanillaFresnel && SharedData::vanillaFresnelSettings.EnableGGX))
#		endif
	{
		specularColor *= complexSpecular;
#		if defined(CAPTURE_REFLECTION_RADIANCE)
		radianceSpecularColor *= complexSpecular;
#		endif
	}
#	endif  // defined (EMAT) && defined(ENVMAP)

#	if defined(CHARACTER_RAIN_SURFACE)
	// Water reflects independently of skin specular strength and the clothing material's masks.
	specularColor += characterRainSpecular;
#		if defined(PBR_MATO)
	projection.specular += characterRainSpecular;
#		endif
#		if defined(CAPTURE_REFLECTION_RADIANCE)
	radianceSpecularColor += characterRainSpecular + radianceRainDifference;
#		endif
#	endif
#	if defined(TRUE_PBR)
	{
		color.xyz *= Color::PBRLightingScale;
		specularColor *= Color::PBRLightingScale;
		indirectLobeWeights.diffuse *= Color::PBRLightingScale;
#		if defined(CAPTURE_REFLECTION_RADIANCE)
		radianceColor *= Color::PBRLightingScale;
		radianceSpecularColor *= Color::PBRLightingScale;
#		endif
	}
#	elif defined(EM_LOD_TERRAIN)
	// The PBR sun specular above already carries the scale.
	const float lodPbrScale = lerp(1.0, Color::PBRLightingScale, lodPbrWeight);
	color.xyz *= lodPbrScale;
	indirectLobeWeights.diffuse *= lodPbrScale;
#	endif

	float3 outputAlbedo = indirectLobeWeights.diffuse * vertexColor.xyz;

	directionalAmbientColor *= outputAlbedo;

#	if defined(SKYLIGHTING)
	float3 skylightingAlbedo = outputAlbedo;
#		if defined(TRUE_PBR)
	skylightingAlbedo /= Color::PBRLightingScale;
#		elif defined(EM_LOD_TERRAIN)
	skylightingAlbedo /= lodPbrScale;
#		endif
	if (SceneAmbient::SkylightingAppliesToAmbient()) {
#		if defined(CAPTURE_REFLECTION_RADIANCE)
		float3 radianceAmbientColor = directionalAmbientColor;
		Skylighting::ApplySkylighting(radianceColor, radianceAmbientColor, skylightingAlbedo, skylightingDiffuse);
#		endif
		Skylighting::ApplySkylighting(color.xyz, directionalAmbientColor, skylightingAlbedo, skylightingDiffuse);
	}
#	endif

#	if defined(TRUE_PBR)
	// Add back-face transmission after Skylighting has occluded the reflected ambient.
	transmittedAmbientColor *= Color::PBRLightingScale * vertexColor;
	[branch] if (any(backAmbientColor > 0.0f))
	{
		backAmbientColor = PBR::GetThinSurfaceBackAmbient(directionalAmbientColor + transmittedAmbientColor, backAmbientColor * Color::PBRLightingScale * vertexColor);
		color.xyz += backAmbientColor;
		transmittedAmbientColor += backAmbientColor;
	}
#	endif

#	if !defined(DEFERRED)
	color.xyz = Color::IrradianceToLinear(color.xyz);
	color.xyz += specularColor;
#		if defined(CAPTURE_REFLECTION_RADIANCE)
	float3 radianceLinearColor = Color::IrradianceToLinear(radianceColor) + radianceSpecularColor;
	float3 directLinearColor = color.xyz;
#		endif
#		if defined(RAYTRACED_ILLUMINATION) && defined(LIGHT_LIMIT_FIX)
	[branch] if (inWorld && !inReflection && !LightLimitFix::FirstPerson)
		color.xyz += ForwardIllumination::Gather(uint2(input.Position.xy), SharedData::GetScreenDepth(input.Position.z)) * Color::IrradianceToLinear(outputAlbedo / Color::PBRLightingScale);
#		endif
	float3 specularNormal = worldNormal;
#		if defined(TRUE_PBR)
	if (thinSurfaceNormals)
		specularNormal = PBR::GetThinSurfaceNormal(specularNormal, viewDirection);
#		endif

	if (any(indirectLobeWeights.specular > 0)
#		if defined(WETNESS_EFFECTS) && !defined(PBR_MATO)
	    || any(wetnessReflectance > 0)
#		endif
	)
#		if defined(DYNAMIC_CUBEMAPS)
#			if defined(SKYLIGHTING)
		color.xyz += indirectLobeWeights.specular * DynamicCubemaps::GetDynamicCubemapSpecularIrradiance(specularNormal, viewDirection, material.Roughness, input.WorldPosition.xyz, skylightingSpecularSH, skylightingSpecularFadeOut);
#			else
		color.xyz += indirectLobeWeights.specular * DynamicCubemaps::GetDynamicCubemapSpecularIrradiance(specularNormal, viewDirection, material.Roughness, input.WorldPosition.xyz);
#			endif
#		else
		color.xyz += indirectLobeWeights.specular * directionalAmbientColor;
#		endif
#	endif

#	if defined(PBR_MATO)
	worldNormal = coverageNormal;
	[branch] if (projection.weight > 0)
	{
		IndirectContext projectedContext = CreateIndirectLightingContext(projection.normal, vertexNormal.xyz, viewDirection);
		IndirectLobeWeights projectedLobes;
		PBR::GetIndirectLobeWeights(projectedLobes, projectedContext, projection.material);

#		if defined(WETNESS_EFFECTS) && defined(DYNAMIC_CUBEMAPS)
		// Both layers share one water film, including its reflection lobe.
		GetWetnessIndirectLobeWeights(projectedLobes, wetnessNormal, waterRoughnessSpecular, projectedContext);
#		endif

#		if defined(EM_TERRAIN_VT_OBJECTS)
		float projectedVertexAO = max3(projectedVertexColor);
#		else
		float projectedVertexAO = vertexAO;
#		endif
		// Deferred SSGI also compensates for the AO baked into the projected albedo via Masks2.x.
		projectedVertexAO = lerp(1, projectedVertexAO, SharedData::truePBRSettings.VertexAOStrength);
#		if defined(SKYLIGHTING)
		const float projectedVisibility = Skylighting::GetSkylightingDiffuse(skylightingSH, input.WorldPosition.xyz, projection.normal, projectedVertexAO);
#		else
		const float projectedVisibility = 1.0;
#		endif

		float3 projectedAmbient = SceneAmbient::ApplyIBL(GetAmbientLighting(projection.normal, inWorld, inReflection), projection.normal, projectedVisibility, input.WorldPosition.xyz, inWorld, inReflection) * projectedLobes.diffuse;
		float3 projectedColor = (projection.diffuse * projection.material.BaseColor + projectedAmbient) * Color::PBRLightingScale;
		projectedAmbient *= Color::PBRLightingScale;
#		if defined(CAPTURE_REFLECTION_RADIANCE)
		float3 radianceProjectedColor = projectedColor + radianceProjectedDiffuseDifference * projection.material.BaseColor * Color::PBRLightingScale;
#		endif

#		if defined(SKYLIGHTING)
		if (SceneAmbient::SkylightingAppliesToAmbient()) {
#			if defined(CAPTURE_REFLECTION_RADIANCE)
			float3 radianceProjectedAmbient = projectedAmbient;
			Skylighting::ApplySkylighting(radianceProjectedColor, radianceProjectedAmbient, projectedLobes.diffuse, projectedVisibility);
#			endif
			Skylighting::ApplySkylighting(projectedColor, projectedAmbient, projectedLobes.diffuse, projectedVisibility);
		}
#		endif
		vertexAO = lerp(vertexAO, projectedVertexAO, projection.weight);

#		if defined(DEFERRED)
		// The G-buffer has one reflection lobe. Store its coverage-weighted parameters.
		specularColor = lerp(specularColor, projection.specular, projection.weight);
		directionalAmbientColor = lerp(directionalAmbientColor, projectedAmbient, projection.weight);
		outputAlbedo = lerp(outputAlbedo, projectedLobes.diffuse * Color::PBRLightingScale, projection.weight);
		indirectLobeWeights.specular = lerp(indirectLobeWeights.specular, projectedLobes.specular, projection.weight);
		material.Roughness = lerp(material.Roughness, projection.material.Roughness, projection.weight);
#		else
		// Forward can resolve each reflection with its own normal and roughness before mixing radiance.
		float3 projectedReflection = projection.specular;
#			if defined(DYNAMIC_CUBEMAPS)
#				if defined(SKYLIGHTING)
		projectedReflection += projectedLobes.specular * DynamicCubemaps::GetDynamicCubemapSpecularIrradiance(projection.normal, viewDirection, projection.material.Roughness, input.WorldPosition.xyz, skylightingSpecularSH, skylightingSpecularFadeOut);
#				else
		projectedReflection += projectedLobes.specular * DynamicCubemaps::GetDynamicCubemapSpecularIrradiance(projection.normal, viewDirection, projection.material.Roughness, input.WorldPosition.xyz);
#				endif
#			else
		projectedReflection += projectedLobes.specular * projectedAmbient;
#			endif
		projectedColor = Color::IrradianceToLinear(projectedColor) + projectedReflection;
#			if defined(CAPTURE_REFLECTION_RADIANCE)
		radianceProjectedColor = Color::IrradianceToLinear(radianceProjectedColor) + projectedReflection + radianceProjectedSpecularDifference;
#				if defined(CHARACTER_RAIN_SURFACE)
		radianceProjectedColor += radianceRainDifference;
#				endif
		radianceLinearColor = lerp(radianceLinearColor + (color.xyz - directLinearColor), radianceProjectedColor, projection.weight);
#			endif
#		endif

		color.xyz = lerp(color.xyz, projectedColor, projection.weight);
#		if defined(CAPTURE_REFLECTION_RADIANCE)
		directLinearColor = color.xyz;
#		endif
	}
#	endif

#	if !defined(DEFERRED)
#		if defined(DYNAMIC_CUBEMAPS) && defined(WETNESS_EFFECTS)
	if (waterRoughnessSpecular < 1)
#			if defined(SKYLIGHTING)
		color.xyz += wetnessReflectance * DynamicCubemaps::GetDynamicCubemapSpecularIrradiance(wetnessNormal, viewDirection, waterRoughnessSpecular, input.WorldPosition.xyz, skylightingSpecularSH, skylightingSpecularFadeOut);
#			else
		color.xyz += wetnessReflectance * DynamicCubemaps::GetDynamicCubemapSpecularIrradiance(wetnessNormal, viewDirection, waterRoughnessSpecular, input.WorldPosition.xyz);
#			endif
#		endif

#		if defined(CHARACTER_RAIN_SURFACE)
	[branch] if (any(characterSpotReflectance > 0.0f))
	{
#			if defined(DYNAMIC_CUBEMAPS)
#				if defined(SKYLIGHTING)
		color.xyz += characterSpotReflectance * DynamicCubemaps::GetDynamicCubemapSpecularIrradiance(characterSpotSurfaceNormal, viewDirection, characterSpotRoughness, input.WorldPosition.xyz, skylightingSpecularSH, skylightingSpecularFadeOut);
#				else
		color.xyz += characterSpotReflectance * DynamicCubemaps::GetDynamicCubemapSpecularIrradiance(characterSpotSurfaceNormal, viewDirection, characterSpotRoughness, input.WorldPosition.xyz);
#				endif
#			else
		color.xyz += characterSpotReflectance * characterRainAmbientColor;
#			endif
	}
#		endif
#		if defined(CAPTURE_REFLECTION_RADIANCE)
	radianceColor = Color::IrradianceToGamma(radianceLinearColor + (color.xyz - directLinearColor));
#		endif
	color.xyz = Color::IrradianceToGamma(color.xyz);
#		if defined(PHYSICAL_SKY)
	// CompositeAerialPerspective is a no-op in world while the view atmosphere composites; skip before paying for the shared sky coordinate.
	if (SharedData::physSkyData.enabled && (inReflection || (inWorld && !ViewAtmosphere::Enabled()))) {
		color.xyz = CompositeLightingAerialPerspective(color.xyz, input.WorldPosition.xyz, input.Position.xy, Stereo::ConvertToStereoUV(screenUV, eyeIndex), inReflection);
#			if defined(CAPTURE_REFLECTION_RADIANCE)
		[branch] if (captureRadiance)
			radianceColor = CompositeLightingAerialPerspective(radianceColor, input.WorldPosition.xyz, input.Position.xy, Stereo::ConvertToStereoUV(screenUV, eyeIndex), inReflection);
#			endif
	}
#		endif

#		if defined(PHYSICAL_SKY) || defined(EXP_HEIGHT_FOG)
	if (SharedData::PostWaterComposite && inWorld && !inReflection) {
		const ViewAtmosphere::Medium medium = ViewMedium::SampleViewMedium(input.WorldPosition.xyz, screenUV, eyeIndex, SampColorSampler);
		const bool additive = (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::AdditiveLighting) != 0;
#			if defined(EXP_HEIGHT_FOG)
		color.xyz = ViewMedium::BlendVanillaFog(color.xyz, input.FogParam, input.WorldPosition.xyz, additive);
#			endif
		color.xyz = ColorManagement::SceneColor::ScaleAndAddLinear(color.xyz, medium.transmittance, additive ? 0.0.xxx : medium.luminance);
	} else
#		endif
	{
		float3 fogColor = Color::Fog(input.FogParam.xyz);
		float fogFactor = input.FogParam.w;
#		if defined(IBL)
		if (SharedData::iblSettings.EnableIBL) {
			fogColor = ImageBasedLighting::GetFogIBLColor(fogColor, input.WorldPosition.xyz);
		}
#		endif
#		if defined(EXP_HEIGHT_FOG)
		float3 vanillaFogColor = fogColor;
		float vanillaFogFactor = fogFactor;
		if (SharedData::exponentialHeightFogSettings.enabled) {
			float4 exponentialHeightFog = ExponentialHeightFog::GetExponentialHeightFogInternal(input.WorldPosition.xyz, SharedData::GetWorldEyePosition(eyeIndex), fogColor, true, float4(input.Position.xy * FrameBuffer::DynamicResolutionParams2.xy, input.Position.z, 1), !inReflection);
			fogColor = exponentialHeightFog.xyz;
			fogFactor = exponentialHeightFog.w;
		}
#		endif
		if ((Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::AdditiveLighting) != 0) {
#		if defined(EXP_HEIGHT_FOG)
			vanillaFogColor = 0.0;
#		endif
			fogColor = 0.0;
		}
		if ((FrameBuffer::FrameParams.y && FrameBuffer::FrameParams.z) || inReflection) {
			// ISSAOComposite's fade (FogColor.w = 1 / frame buffer range); reflections skip the composite.
			float fogFade = inReflection ? 1.0 : FogColor.w;
#		if defined(EXP_HEIGHT_FOG)
			if (SharedData::exponentialHeightFogSettings.enabled) {
				fogFade = ExponentialHeightFog::GetVanillaFogFade(fogFade);
				if (!ExponentialHeightFog::ShouldDisableVanillaFog()) {
					color.xyz = Color::BlendFog(color.xyz, vanillaFogColor, vanillaFogFactor);
#			if defined(CAPTURE_REFLECTION_RADIANCE)
					radianceColor = Color::BlendFog(radianceColor, vanillaFogColor, vanillaFogFactor);
#			endif
				}
				color.xyz = lerp(color.xyz, fogColor, fogFactor);
#			if defined(CAPTURE_REFLECTION_RADIANCE)
				radianceColor = lerp(radianceColor, fogColor, fogFactor);
#			endif
			} else {
				color.xyz = Color::BlendFog(color.xyz, fogColor, fogFactor);
#			if defined(CAPTURE_REFLECTION_RADIANCE)
				radianceColor = Color::BlendFog(radianceColor, fogColor, fogFactor);
#			endif
			}
#		else
			color.xyz = Color::BlendFog(color.xyz, fogColor, fogFactor);
#			if defined(CAPTURE_REFLECTION_RADIANCE)
			radianceColor = Color::BlendFog(radianceColor, fogColor, fogFactor);
#			endif
#		endif
			color.xyz *= fogFade;
		}
	}
#	endif

#	if defined(TESTCUBEMAP) && defined(ENVMAP) && defined(DYNAMIC_CUBEMAPS)
	baseColor.xyz = 0.0;
	specularColor = 0.0;
	diffuseColor = 0.0;
	dynamicCubemap = true;
	envColor = 1.0;
	material.Roughness = 0.0;
	color.xyz = 0;
#	endif

#	if defined(LANDSCAPE)
	psout.Diffuse.w = 0;
#	else
	{
#		if defined(ILLUMINATION_DIRECT_RECEIVER)
		float alpha = receiverAlpha;
#		elif !defined(DO_ALPHA_TEST) || defined(SPARKLE)
		float alpha = baseColor.w;
#			if defined(EMAT) && !defined(LANDSCAPE)
#				if defined(PARALLAX)
		alpha = TexColorSampler.SampleBias(SampColorSampler, uvOriginal, SharedData::MipBias).w;
#				elif defined(TRUE_PBR)
		[branch] if (PBRParallax)
		{
			alpha = TexColorSampler.SampleBias(SampColorSampler, uvOriginal, SharedData::MipBias).w;
		}
#				endif
#			endif
#			if defined(DO_ALPHA_TEST)
		[branch] if ((Permutation::PixelShaderDescriptor & Permutation::LightingFlags::AdditionalAlphaMask) != 0)
		{
			uint2 alphaMask = input.Position.xy;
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

			float testTmp = 0;
			if (MaterialData.z - maskValues[alphaMask.x] < 0) {
				discard;
			}
		}
		else
#			endif  // defined(DO_ALPHA_TEST)
		{
			alpha *= MaterialData.z;
		}
#			if !(defined(TREE_ANIM) || defined(LODOBJECTSHD) || defined(LODOBJECTS))
		alpha *= input.Color.w;
#			endif  // !(defined(TREE_ANIM) || defined(LODOBJECTSHD) || defined(LODOBJECTS))
#			if defined(DO_ALPHA_TEST)
#				if defined(DEPTH_WRITE_DECALS)
		if (alpha - 0.0156862754 < 0) {
			discard;
		}
		alpha = saturate(1.05 * alpha);
#				endif  // DEPTH_WRITE_DECALS
		if (alpha - AlphaTestRefRS < 0) {
			discard;
		}
#			endif      // DO_ALPHA_TEST
#		endif

#		if defined(ANISOTROPIC_ALPHA)
		// Uniform alpha material settings
		uint AlphaMaterialModel = ExtendedTranslucency::GetMaterialModelFromDescriptor(Permutation::ExtraFeatureDescriptor);
		float AlphaMaterialReduction = 0.f;
		float AlphaMaterialSoftness = 0.f;
		float AlphaMaterialStrength = 0.f;
		[branch] if (AlphaMaterialModel == ExtendedTranslucency::MaterialModel::Default)
		{
			AlphaMaterialModel = SharedData::extendedTranslucencySettings.MaterialModel;
			AlphaMaterialReduction = SharedData::extendedTranslucencySettings.Reduction;
			AlphaMaterialSoftness = SharedData::extendedTranslucencySettings.Softness;
			AlphaMaterialStrength = SharedData::extendedTranslucencySettings.Strength;
		}

		[branch] if (ExtendedTranslucency::IsValidMaterial(AlphaMaterialModel))
		{
			if (alpha >= 0.0156862754 && alpha < 1.0) {
				float resolvedOpacity = -1;
#			if defined(RAYTRACED_ILLUMINATION) && defined(NATIVE_LLF) && !defined(DEFERRED)
				const uint layer = ExtendedTranslucency::GetMaterialModelFromDescriptor(Permutation::ExtraFeatureDescriptor);
#				if defined(SKINNED) || !defined(MODELSPACENORMALS)
				const float3 alphaNormal = AlphaMaterialModel == ExtendedTranslucency::MaterialModel::AnisotropicFabric ? tbnTr[2] : worldNormal.xyz;
				resolvedOpacity = ForwardIllumination::OpacityResponse(alpha, layer, AlphaMaterialModel, viewDirection, alphaNormal, tbnTr[0], tbnTr[1]);
#				else
				if (AlphaMaterialModel != ExtendedTranslucency::MaterialModel::AnisotropicFabric)
					resolvedOpacity = ForwardIllumination::OpacityResponse(alpha, layer, AlphaMaterialModel, viewDirection, worldNormal.xyz, 0, 0);
#				endif
#			endif
				[branch] if (resolvedOpacity >= 0) {
					alpha = resolvedOpacity;
				} else {
					float originalAlpha = alpha;
					alpha = alpha * (1.0 - AlphaMaterialReduction);
					[branch] if (AlphaMaterialModel == ExtendedTranslucency::MaterialModel::AnisotropicFabric)
					{
#			if defined(SKINNED) || !defined(MODELSPACENORMALS)
						alpha = ExtendedTranslucency::GetViewDependentAlphaFabric2D(alpha, viewDirection, tbnTr);
#			else
						alpha = ExtendedTranslucency::GetViewDependentAlphaFabric1D(alpha, viewDirection, worldNormal.xyz);
#			endif
					}
					else if (AlphaMaterialModel == ExtendedTranslucency::MaterialModel::IsotropicFabric)
					{
						alpha = ExtendedTranslucency::GetViewDependentAlphaFabric1D(alpha, viewDirection, worldNormal.xyz);
					}
					else
					{
						alpha = ExtendedTranslucency::GetViewDependentAlphaNaive(alpha, viewDirection, worldNormal.xyz);
					}
					alpha = saturate(ExtendedTranslucency::SoftClamp(alpha, 2.0f - AlphaMaterialSoftness));
					alpha = lerp(alpha, originalAlpha, AlphaMaterialStrength);
				}
			}
		}
#		endif  // ANISOTROPIC_ALPHA

		psout.Diffuse.w = alpha;
	}
#	endif

#	if defined(LIGHT_LIMIT_FIX) && defined(LLFDEBUG) && !defined(NATIVE_LLF)
	if (SharedData::lightLimitFixSettings.EnableLightsVisualisation) {
		psout.Diffuse.xyz = LightLimitFix::LLFDebugGetVizColor(
			llfDebug,
			Color::TurboColormap(LightLimitFix::NumStrictLights >= 7.0),
			Color::TurboColormap((float)LightLimitFix::NumStrictLights / 15.0),
			Color::TurboColormap((float)numClusteredLights / MAX_CLUSTER_LIGHTS),
			float3(dirSoftShadow, dirDetailedShadow, 0.0),
			color.xyz);
		baseColor.xyz = 0.0;
	} else {
		psout.Diffuse.xyz = color.xyz;
	}
#	else
	psout.Diffuse.xyz = color.xyz;
#	endif  // defined(LIGHT_LIMIT_FIX)

#	if defined(DEFERRED)
	psout.MotionVectors.xy = screenMotionVector.xy;
	psout.MotionVectors.zw = float2(0, psout.Diffuse.w);

#		if defined(TERRAIN_BLENDING)
	[flatten] if (SharedData::terrainBlendingSettings.Enabled)
	{
		psout.Diffuse.w = blendFactorTerrain;
	}
#		endif

	psout.MotionVectors.zw = float2(0.0, psout.Diffuse.w);
	psout.Specular = float4(specularColor, psout.Diffuse.w);
	psout.Albedo = float4(outputAlbedo, psout.Diffuse.w);

#		if defined(WETNESS_EFFECTS)
	indirectLobeWeights.specular += wetnessReflectance;
	// The G-buffer holds one reflection lobe, so only let the water film take over when it is the smoother surface.
	if (waterRoughnessSpecular < material.Roughness) {
		screenSpaceNormal = normalize(FrameBuffer::WorldToView(wetnessNormal, false, eyeIndex));
		material.Roughness = waterRoughnessSpecular;
	}
#			if defined(CHARACTER_RAIN_SURFACE)
	// One deferred lobe approximates the coat; filtered edges retain the underlying material response.
	[branch] if (characterCoatMask > 0.0f)
	{
		float characterReflectionWeight = CharacterRainSpots::GetCoatWeight(characterCoatMask, characterCoatIntensity);
		material.Roughness = lerp(material.Roughness, min(material.Roughness, characterSpotRoughness), characterReflectionWeight);
		screenSpaceNormal = normalize(lerp(screenSpaceNormal,
			FrameBuffer::WorldToView(characterSpotSurfaceNormal, false, eyeIndex), characterReflectionWeight));
		indirectLobeWeights.specular += characterSpotReflectance;
	}
#			endif
#		endif

	psout.Reflectance = float4(indirectLobeWeights.specular, psout.Diffuse.w);
	psout.NormalGlossiness = float4(GBuffer::EncodeNormal(screenSpaceNormal), saturate(1.0 - material.Roughness), psout.Diffuse.w);

#		if defined(TRUE_PBR)
	float masksZ = Color::RGBToYCoCg(directionalAmbientColor + transmittedAmbientColor).x;
#		else
	float masksZ = Color::RGBToYCoCg(directionalAmbientColor).x;
#		endif

	float masks2AO = vertexAO;
#		if defined(SSS) && defined(SKIN)
	float skinSSSAmount = baseColor.a;
#			if defined(CS_SKIN_SHADING)
	if (skinEnabled)
		skinSSSAmount *= skinData.sssParams.z;
#			endif
#			if defined(FUR_SHELLS)
	if (input.FurShell > 0.0)
		skinSSSAmount = 0.0;
#			endif
#			if defined(SSPP_ACTOR_COATINGS)
	skinSSSAmount *= 1 - actorCoating.x;
#			endif
	// Smallest normal R11G11B10_FLOAT value.
	skinSSSAmount = skinSSSAmount < 6.103515625e-5 ? 0.0 : saturate(skinSSSAmount);
	if (skinSSSAmount > 0.0) {
		masks2AO = 1.0;
#			if defined(CS_SKIN_SHADING)
		masks2AO = saturate(max(skinDiffuseAO, max3(psout.Albedo.xyz)));
		psout.Albedo.xyz /= max(masks2AO, EPSILON_DIVISION);
#			endif
	}
	psout.Masks = float4(skinSSSAmount, !(Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::IsBeastRace), masksZ, psout.Diffuse.w);
#		else
	psout.Masks = float4(0, 0, masksZ, psout.Diffuse.w);
#			if defined(HAIR)
	// A 0/1 blend factor makes the Masks write replace or leave the pixel, so the shadow is not mixed with the surface behind.
	psout.Masks.y = dirDetailedShadow;
	psout.Masks.w = step(0.5, psout.Diffuse.w);
#			endif
#		endif

#		if defined(RAYTRACED_ILLUMINATION) && !defined(SKIN) && !defined(HAIR) && !defined(EYE)
	[branch] if (nativeExtended || (Permutation::ExtraFeatureDescriptor & kIlluminationPhysicalDraw)) {
		float filmCoverage = 0;
#			if defined(WETNESS_EFFECTS)
		filmCoverage = saturate(wetnessState.glossinessSpecular);
#				if defined(CHARACTER_RAIN_SURFACE)
		filmCoverage = max(filmCoverage, CharacterRainSpots::GetCoatWeight(characterCoatMask, characterCoatIntensity));
#				endif
#			endif
		psout.Masks.y = (nativeExtended ? kIlluminationExtendedMask : kIlluminationDryMask) + filmCoverage;
#			if defined(SSPP_ACTOR_COATINGS)
		if (actorCoating.x > 0)
			psout.Masks.y = (nativeExtended ? kIlluminationExtendedBloodMask : kIlluminationBloodMask) + saturate(actorCoating.x);
#			endif
		if (nativeOwnsDirect)
			psout.Masks.y += kIlluminationOwnedOffset;
	}
#		endif
#		if defined(ILLUMINATION_PRIMARY_RECEIVER) && !defined(HAIR) && !defined(TREE_ANIM) && !(defined(SSS) && defined(SKIN))
	// Hair shadow, tree motion and skin profiles need their original Masks.y values.
	if (actorMismatch)
		psout.Masks.y += kIlluminationMismatchOffset;
#		endif

	uint neuralRenderingCategory = NeuralRenderingCategory::None;
#		if defined(FACEGEN) || defined(FACEGEN_RGB_TINT)
	neuralRenderingCategory = NeuralRenderingCategory::Skin;
#		elif defined(HAIR)
	neuralRenderingCategory = NeuralRenderingCategory::Hair;
#		elif defined(EYE)
	neuralRenderingCategory = NeuralRenderingCategory::Eyes;
#		elif defined(TREE_ANIM)
	neuralRenderingCategory = NeuralRenderingCategory::Foliage;
#		elif defined(LANDSCAPE) || defined(LODLANDSCAPE) || defined(LODLANDNOISE)
	neuralRenderingCategory = NeuralRenderingCategory::Landscape;
#		else
	if (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::IsEye)
		neuralRenderingCategory = NeuralRenderingCategory::Eyes;
	else if (Permutation::PixelShaderDescriptor & Permutation::LightingFlags::CharacterLight)
#			if defined(ENVMAP)
		neuralRenderingCategory = NeuralRenderingCategory::Metal;
#			else
		neuralRenderingCategory = NeuralRenderingCategory::Cloth;
#			endif
#		endif

#		if defined(SSPP_ACTOR_COATINGS) && defined(SSS) && defined(SKIN)
	psout.Masks.y *= 1 - actorCoating.x;
#		endif
#		if defined(SCREEN_SPACE_PHYSICAL_PARTICLES) && defined(TREE_ANIM)
	if (VegetationMotion::InMarkerRange(input.WorldPosition.xyz))
#				if defined(RAYTRACED_ILLUMINATION)
		psout.Masks.xy = float2(0, VegetationMotion::Marker + psout.Masks.y);
#				else
		psout.Masks.xy = float2(0, VegetationMotion::Marker);
#				endif
#		endif
	// Stored as 1 - AO so the cleared default (0) means no occlusion
	// for pixels nothing writes (sky, water).
	// A blended class ID decodes to None, so hair snaps to fully replace or leave the category.
	float masks2Blend = psout.Diffuse.w;
#		if defined(HAIR)
	masks2Blend = step(0.5, psout.Diffuse.w);
#		endif
	psout.Masks2 = float4(1.0 - masks2AO, NeuralRenderingCategory::Encode(neuralRenderingCategory), 0, masks2Blend);

	// Additive layers (e.g. weapon blood sheen) only add light, so keep the normals and glossiness beneath them
	const bool additiveLighting = Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::AdditiveLighting;
	float stochasticBlend = !additiveLighting && (screenNoise * screenNoise) < psout.Diffuse.w ? 1.0 : 0.0;
	psout.NormalGlossiness.w = stochasticBlend;
#	endif

#	if !defined(DEFERRED)
	const float4 auxiliaryDiffuse = psout.Diffuse;
#	endif

	const bool gammaRenderTarget = ENABLE_LL && (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::GammaRenderTarget);
	if (gammaRenderTarget) {
		psout.Diffuse.xyz = Color::SceneLinearToGamma(psout.Diffuse.xyz);
#	if defined(CAPTURE_REFLECTION_RADIANCE)
		radianceColor = Color::SceneLinearToGamma(radianceColor);
#	endif
	}

#	if !defined(HDR_OUTPUT)  // Do not apply gamma correction before we pass to ISHDR.
	if ((!inWorld && !inReflection) && SharedData::linearLightingSettings.enableLinearLighting) {
		psout.Diffuse.xyz = Color::LinearToSrgb(psout.Diffuse.xyz);
	}
#	endif

#	if defined(CHARACTER_RAIN_SURFACE)
	if (SharedData::wetnessEffectsSettings.CharacterSpotDebug && characterRainSurface && inWorld) {
		float characterDebugMask = SharedData::wetnessEffectsSettings.CharacterSpotDebug == CharacterRainSpots::SurfaceDebugMode ? 1.0f :
		                                                                                                                           (SharedData::wetnessEffectsSettings.CharacterSpotDebug == CharacterRainSpots::WeaponDebugMode ? float(heldWeapon) : characterSpotMask);
		psout.Diffuse.xyz = characterDebugMask.xxx;
#		if defined(DEFERRED)
		psout.Specular.xyz = 0.0f;
		psout.Albedo.xyz = 0.0f;
		psout.Reflectance.xyz = 0.0f;
#		endif
	}
#	endif

#	if !defined(DEFERRED)
	float3 ssrNormal = screenSpaceNormal;
	ssrNormal.z = max(0.001, sqrt(8.0 - 8.0 * ssrNormal.z));
	ssrNormal.xy /= ssrNormal.zz;

	float4 normalAndSSR;
	normalAndSSR.xy = ssrNormal.xy + 0.5.xx;
	normalAndSSR.z = 0.0;
	normalAndSSR.w = SSRParams.w * smoothstep(SSRParams.x - 1e-5, SSRParams.y, normal.w);

	const bool outputColorToAuxiliaryTarget = SSRParams.z > 1e-5;
	psout.NormalGlossiness = outputColorToAuxiliaryTarget ? (gammaRenderTarget ? auxiliaryDiffuse : psout.Diffuse) : normalAndSSR;
	psout.MotionVectors = outputColorToAuxiliaryTarget ? float4(1, 0, 0, 1) : float4(screenMotionVector, 0, 1);
#	endif

#	if defined(EYE) && !defined(DEFERRED)
	// The forward eye pass has no deferred write, so without this the head's Skin value stays under the eyes.
	// The vanilla eye atlas holds the lash strands below this uv; another layout classifies them as Eyes.
	static const float2 kEyeLashMaxUV = float2(0.8, 0.47);
	const uint eyeCategory = all(input.TexCoord0.xy < kEyeLashMaxUV) ? NeuralRenderingCategory::Hair : NeuralRenderingCategory::Eyes;
	psout.Masks2 = float4(1.0 - vertexAO, NeuralRenderingCategory::Encode(eyeCategory), 0, step(0.5, psout.Diffuse.w));
#	endif

#	if defined(EMAT)
#		undef COMPUTE_TERRAIN_SHADOW_BASE
#		undef EVAL_TERRAIN_DIR_SHADOW
#		undef LANDSCAPE_PARALLAX_ENABLED
#	endif

	psout.Diffuse.rgb = PreExposure::EncodeScene(psout.Diffuse.rgb);
#	if defined(DEFERRED)
	psout.Specular.rgb = PreExposure::EncodeScene(psout.Specular.rgb);
#	else
	if (outputColorToAuxiliaryTarget)
		psout.NormalGlossiness.rgb = PreExposure::EncodeScene(psout.NormalGlossiness.rgb);
#	endif

#	if defined(CAPTURE_REFLECTION_RADIANCE)
	psout.ReflectionRadiance = captureRadiance ? float4(radianceColor, psout.Diffuse.w) : psout.Diffuse;
#	endif

#	if defined(FUR_SHELLS_DEPTH)
	psout = (PS_OUTPUT)0;
#	endif

	return psout;
}

#endif  // PSHADER
