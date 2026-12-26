#ifndef __PERMUTATION_DEPENDENCY_HLSL__
#define __PERMUTATION_DEPENDENCY_HLSL__

namespace Permutation
{

	namespace SkyTechnique
	{
		static const uint SunOcclude = 0;
		static const uint SunGlare = 1;
		static const uint MoonAndStarsMask = 2;
		static const uint Stars = 3;
		static const uint Clouds = 4;
		static const uint CloudsLerp = 5;
		static const uint CloudsFade = 6;
		static const uint Texture = 7;
		static const uint Sky = 8;
	}

	namespace LightingTechnique
	{
		static const uint Glowmap = 2;
		static const uint TreeAnim = 12;
		static const uint MTLandLODBlend = 19;
	}

	namespace LightingFlags
	{
		static const uint VertexColor = (1 << 0);
		static const uint Skinned = (1 << 1);
		static const uint ModelSpaceNormals = (1 << 2);
		// Flags 3 to 8 are unused by vanilla; Community Shaders uses 3 to 5 (TruePbr, Deferred, LandscapeSeams)
		static const uint LandscapeSeams = (1 << 5);  // Pixel lookup strips it, so it reaches the shader at runtime
		static const uint Specular = (1 << 9);
		static const uint SoftLighting = (1 << 10);
		static const uint RimLighting = (1 << 11);
		static const uint BackLighting = (1 << 12);
		static const uint ShadowDir = (1 << 13);
		static const uint DefShadow = (1 << 14);
		static const uint ProjectedUV = (1 << 15);
		static const uint DepthWriteDecals = (1 << 15);  // (HAIR technique only)
		static const uint AnisoLighting = (1 << 16);
		static const uint AmbientSpecular = (1 << 17);
		static const uint WorldMap = (1 << 18);
		static const uint BaseObjectIsSnow = (1 << 19);
		static const uint DoAlphaTest = (1 << 20);
		static const uint Snow = (1 << 21);
		static const uint CharacterLight = (1 << 22);
		static const uint AdditionalAlphaMask = (1 << 23);
	}

	namespace WaterFlags
	{
		static const uint NormalTexCoord = (1 << 1);
		static const uint Reflections = (1 << 2);
		static const uint Refractions = (1 << 3);
		static const uint Depth = (1 << 4);
		static const uint Interior = (1 << 5);
		static const uint Wading = (1 << 6);
		static const uint VertexAlphaDepth = (1 << 7);
		static const uint Cubemap = (1 << 8);
		static const uint Flowmap = (1 << 9);
		static const uint BlendNormals = (1 << 10);
	}

	namespace EffectFlags
	{
		static const uint GrayscaleToColor = (1 << 19);
		static const uint GrayscaleToAlpha = (1 << 20);
		static const uint IgnoreTexAlpha = (1 << 21);
		static const uint SkyObject = (1 << 24);
	}

	namespace ExtraFlags
	{
		static const uint InWorld = (1 << 0);
		static const uint InReflection = (1 << 1);
		static const uint IsBeastRace = (1 << 2);
		static const uint GrassSphereNormal = (1 << 3);
		static const uint IsSun = (1 << 4);
		static const uint SuppressExternalEmittance = (1 << 5);
		static const uint AdditiveLighting = (1 << 6);
		static const uint SourceAlphaBlend = (1 << 8);
		static const uint IsAurora = (1 << 10);
		static const uint IsMoon = (1 << 11);
		static const uint NoSkyScattering = (1 << 9);
		static const uint IsSecunda = (1 << 14);
		static const uint ProjectedTextureIsSRGB = (1 << 12);
		static const uint GrassPBR = (1 << 13);
		static const uint WaterFlowmapAtlas = (1 << 15);
		static const uint HairNormalFlow = (1 << 16);
		// Fork-only flags reserve the high end so upstream's next sequential flag never collides.
		static const uint TreeBend = (1u << 28);
		static const uint IsEye = (1u << 31);
		static const uint IsCharacterRainSurface = (1u << 30);
		static const uint IsHeldWeapon = (1u << 29);
		static const uint GammaRenderTarget = (1u << 27);
		static const uint CaptureReflectionRadiance = (1u << 26);
		static const uint MenuItem = (1u << 20);
		static const uint CarriedShadowLight = (1u << 19);
#if defined(SNOW_COVER) && defined(PSHADER)
		static const uint NoSnow = (1u << 25);
		static const uint NoFoliageTint = (1u << 24);
		static const uint SnowRooftop = (1u << 23);
		static const uint SnowLODTree = (1u << 22);
		static const uint SnowInactive = (1u << 21);
#endif
	}

	namespace ExtraFeatureFlags
	{
		static const int THLand0HasDisplacement = (1 << 0);
		static const int THLand1HasDisplacement = (1 << 1);
		static const int THLand2HasDisplacement = (1 << 2);
		static const int THLand3HasDisplacement = (1 << 3);
		static const int THLand4HasDisplacement = (1 << 4);
		static const int THLand5HasDisplacement = (1 << 5);
		static const int THLandHasDisplacement = (1 << 9);
		static const int TVMeshVariation = (1 << 10);
		static const int TerrainNoBlend = (1 << 11);  // the mesh opts out of Terrain Blending
		// Fork-only flags reserve the high end so upstream's next sequential flag never collides.
		static const uint FirstPersonView = (1u << 31);
	}

	cbuffer PerShader : register(b4)
	{
		uint VertexShaderDescriptor;
		uint PixelShaderDescriptor;
		uint ExtraShaderDescriptor;
		uint ExtraFeatureDescriptor;

		float EffectRadius;
		float WindIntensityOverride;
		uint OverrideWindIntensity;
		uint EnableGrassWindSpringBend;

		float TreeWindUpperBendRange;
		float TreeWindMaximumDisplacementPercent;
		float TreeBendModelSensitivity;
		float TreeLeafModelSensitivity;

		float TreeTransientWindInfluence;
		float TrunkWindBendSensitivity;
		float TreeLeafBaseWindFlutterGain;
		uint EnableAmbientGrassWind;

		float MaterialEmissiveMultiplier;  // Interior Sun window glow scale for this lighting draw, 1 otherwise
		float GrassWindFlutterStrength;
		float GrassWindFlutterFrequency;
		float GrassWindSensitivity;

		float TreeWindBoundsBase;
		float TreeWindBoundsHeight;
		float TreeWindTrunkGustInfluence;
		float TreeLeafGustInfluence;

		float TreeTransientMaximumBendMultiplier;
		float TreeLeafTransientWindInfluence;
		float TreeLeafTransientFlutterMaximum;
		float GrassWindCompressionToBend;

		float4 TreeWindProbeBase;
		float4 TreeWindProbeTop;
		float GrassCanopyHeight;
		float3 canopyPadding;

		float4 PerDrawFeatureData[6];

		// Extended Materials height pyramid slices of the draw's height sources, two 16-bit
		// slices per component (ExtendedMaterials::HeightPyramidSlice).
		uint4 HeightPyramidSlices;
	};

	bool IsReflectionRadianceCapture()
	{
		const uint flags = ExtraFlags::InReflection | ExtraFlags::CaptureReflectionRadiance;
		return (ExtraShaderDescriptor & flags) == flags;
	}

	// The flat first-person pass moves CameraPosAdjust near the origin, so adding it gives no world position there.
	bool IsFirstPersonView()
	{
		return (ExtraFeatureDescriptor & ExtraFeatureFlags::FirstPersonView) != 0;
	}

}

#include "Common/PreExposure.hlsli"
#endif  // __PERMUTATION_DEPENDENCY_HLSL__
