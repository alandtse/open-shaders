#pragma once

// CommonLibVR's RE:: headers no longer transitively pull this in (they use their own
// REX::W32 D3D11 reimplementation); the real Windows SDK types below need it directly.
#include <d3d11.h>

#include <atomic>
#include <d3d11.h>

struct CloudShadows;
struct CloudRelight;
struct ProceduralSun;
struct DynamicCubemaps;
struct VolumetricShadows;
struct LODShadows;
struct ExtendedHorizon;
struct ExtendedMaterials;
struct GrassCollision;
struct GrassLighting;
struct FoliageLighting;
struct GrassOptimizations;
struct HairSpecular;
struct IBL;
struct LightLimitFix;
struct LinearLighting;
struct LODBlending;
struct InteriorSun;
struct FurShells;
struct DetailMaps;
struct PhysicalSky;
struct RealRain;
struct ScreenSpaceGI;
struct ScreenSpaceShadows;
struct Skylighting;
struct TerrainVariation;
struct SkySync;
struct SubsurfaceScattering;
struct TerrainBlending;
struct TerrainHelper;
struct TerrainShadows;
struct TreeWind;
struct UnifiedWater;
struct VanillaFresnel;
struct VolumetricLighting;
struct VR;
class ViewAtmosphere;
struct WaterEffects;
struct SceneSelector;
struct PerformanceOverlay;
struct ScreenSpacePhysicalParticlesFeature;
struct PhysicalBlood;
struct PhysicalLeaves;
struct PhysicalSnow;
struct WetnessEffects;
struct ExtendedTranslucency;
struct Upscaling;
class Profiler;
struct CSEditor;
struct CSUtility;
struct Wind;
struct Effects11;
struct ExponentialHeightFog;
struct HDRDisplay;
struct PostProcessing;
struct ScreenshotFeature;
struct SnowCover;
struct SnowDeformation;
struct Skin;
struct SceneManager;
struct ReverseZ;
struct ProceduralAurora;
struct AtmosphericOptics;
struct DX12Control;

class State;
class Deferred;
struct TruePBR;
struct DeveloperTools;
class RenderDoc;
class RemoteControl;
class Menu;
class SceneSettingsManager;
class TerrainHeightMap;
class HiZPyramid;

namespace SIE
{
	class ShaderCache;
	class ShaderFileDependencyTracker;
}

/**
 * @brief Initializes core singletons (ShaderCache, State, Menu, Deferred).
 */
void OnInit();

/**
 * @brief Resolves runtime game pointers, RTTI relocations, and D3D device references.
 */
void ReInit();

/**
 * @brief Caches late-binding game singletons (player, sky, INI settings).
 */
void OnDataLoaded();

/**
 * @brief Signals shader compilation to stop.
 */
void OnGameWindowClose();

/**
 * @brief Installs Detours hooks on the device context's Map/Unmap vtable slots to capture per-frame constant buffer data.
 * @param a_context The D3D11 device context to hook.
 */
void InstallD3DHooks(ID3D11DeviceContext* a_context);
namespace globals
{
	namespace d3d
	{
		extern ID3D11Device* device;
		extern ID3D11DeviceContext* context;
		extern IDXGISwapChain* swapChain;
	}

	namespace features
	{
		extern CloudShadows cloudShadows;
		extern CloudRelight cloudRelight;
		extern ProceduralSun proceduralSun;
		extern DynamicCubemaps dynamicCubemaps;
		extern VolumetricShadows volumetricShadows;
		extern LODShadows lodShadows;
		extern ExtendedHorizon extendedHorizon;
		extern ExtendedMaterials extendedMaterials;
		extern GrassCollision grassCollision;
		extern GrassLighting grassLighting;
		extern FoliageLighting foliageLighting;
		extern GrassOptimizations grassOptimizations;
		extern HairSpecular hairSpecular;
		extern IBL ibl;
		extern LightLimitFix lightLimitFix;
		extern LinearLighting linearLighting;
		extern LODBlending lodBlending;
		extern InteriorSun interiorSun;
		extern FurShells furShells;
		extern DetailMaps detailMaps;
		extern PhysicalSky physicalSky;
		extern RealRain realRain;
		extern ScreenSpaceGI screenSpaceGI;
		extern ScreenSpaceShadows screenSpaceShadows;
		extern Skylighting skylighting;
		extern TerrainVariation terrainVariation;
		extern SkySync skySync;
		extern SubsurfaceScattering subsurfaceScattering;
		extern TerrainBlending terrainBlending;
		extern TerrainHelper terrainHelper;
		extern TerrainShadows terrainShadows;
		extern TreeWind treeWind;
		extern UnifiedWater unifiedWater;
		extern VanillaFresnel vanillaFresnel;
		extern VolumetricLighting volumetricLighting;
		extern VR vr;
		extern ViewAtmosphere viewAtmosphere;
		extern WaterEffects waterEffects;
		extern SceneSelector sceneSelector;
		extern PerformanceOverlay performanceOverlay;
		extern ScreenSpacePhysicalParticlesFeature screenSpacePhysicalParticles;
		extern PhysicalBlood physicalBlood;
		extern PhysicalLeaves physicalLeaves;
		extern PhysicalSnow physicalSnow;
		extern WetnessEffects wetnessEffects;
		extern ExtendedTranslucency extendedTranslucency;
		extern Upscaling upscaling;
		extern HDRDisplay hdrDisplay;
		extern Effects11 effects11;
		extern DeveloperTools developerTools;
		// Developer Tools components, not features: driven by developerTools.
		extern RenderDoc renderDoc;
		extern RemoteControl remoteControl;
		extern ScreenshotFeature screenshotFeature;
		extern CSEditor csEditor;
		extern CSUtility csUtility;
		extern Wind wind;
		extern ExponentialHeightFog exponentialHeightFog;
		extern TruePBR truePBR;
		extern SnowCover snowCover;
		extern SnowDeformation snowDeformation;
		extern Skin skin;
		extern ReverseZ reverseZ;
		extern PostProcessing postProcessing;
		extern SceneManager sceneManager;
		extern ProceduralAurora proceduralAurora;
		extern AtmosphericOptics atmosphericOptics;
		extern DX12Control dx12Control;

		namespace llf
		{
			extern void** normalDepthBuffer;
			extern void** readOnlyDepthBuffer;
		}
	}

	/** @brief GPU constant buffer layout matching Skyrim's per-frame camera data. */
	struct FrameBuffer
	{
		Matrix CameraView;
		Matrix CameraProj;
		Matrix CameraViewProj;
		Matrix CameraViewProjUnjittered;
		Matrix CameraPreviousViewProjUnjittered;
		Matrix CameraProjUnjitteredInverse;
		Matrix CameraProjUnjittered;
		Matrix CameraViewInverse;
		Matrix CameraViewProjInverse;
		Matrix CameraProjInverse;
		float4 CameraPosAdjust;
		float4 CameraPreviousPosAdjust;
		float4 FrameParams;
		float4 DynamicResolutionParams1;
		float4 DynamicResolutionParams2;
	};

	struct FrameBufferVR
	{
		// Must match HLSL VR layout exactly - packoffsets c0 to c86
		Matrix CameraView[2];
		Matrix CameraProj[2];
		Matrix CameraViewProj[2];
		Matrix CameraViewProjUnjittered[2];
		Matrix CameraPreviousViewProjUnjittered[2];
		Matrix CameraProjUnjittered[2];
		Matrix CameraProjUnjitteredInverse[2];
		Matrix CameraViewInverse[2];
		Matrix CameraViewProjInverse[2];
		Matrix CameraProjInverse[2];
		float4 CameraPosAdjust[2];
		float4 CameraPreviousPosAdjust[2];
		float4 FrameParams;
		float4 DynamicResolutionParams1;
		float4 DynamicResolutionParams2;
	};

	union FrameBufferCache
	{
		FrameBuffer nonVR;
		FrameBufferVR vr;

		// Helper functions for VR-agnostic access to eye 0 (or single eye).
		// Keep raw module VR checks in this header block to avoid relying on game::isVR declaration order.
		const Matrix& GetCameraView(uint32_t eyeIndex = 0) const
		{
			return REL::Module::IsVR() ? vr.CameraView[eyeIndex] : nonVR.CameraView;
		}
		const Matrix& GetCameraProj(uint32_t eyeIndex = 0) const
		{
			return REL::Module::IsVR() ? vr.CameraProj[eyeIndex] : nonVR.CameraProj;
		}
		const Matrix& GetCameraViewProj(uint32_t eyeIndex = 0) const
		{
			return REL::Module::IsVR() ? vr.CameraViewProj[eyeIndex] : nonVR.CameraViewProj;
		}
		const Matrix& GetCameraViewProjUnjittered(uint32_t eyeIndex = 0) const
		{
			return REL::Module::IsVR() ? vr.CameraViewProjUnjittered[eyeIndex] : nonVR.CameraViewProjUnjittered;
		}
		const Matrix& GetCameraPreviousViewProjUnjittered(uint32_t eyeIndex = 0) const
		{
			return REL::Module::IsVR() ? vr.CameraPreviousViewProjUnjittered[eyeIndex] : nonVR.CameraPreviousViewProjUnjittered;
		}
		const Matrix& GetCameraProjUnjittered(uint32_t eyeIndex = 0) const
		{
			return REL::Module::IsVR() ? vr.CameraProjUnjittered[eyeIndex] : nonVR.CameraProjUnjittered;
		}
		const Matrix& GetCameraProjUnjitteredInverse(uint32_t eyeIndex = 0) const
		{
			return REL::Module::IsVR() ? vr.CameraProjUnjitteredInverse[eyeIndex] : nonVR.CameraProjUnjitteredInverse;
		}
		const Matrix& GetCameraViewInverse(uint32_t eyeIndex = 0) const
		{
			return REL::Module::IsVR() ? vr.CameraViewInverse[eyeIndex] : nonVR.CameraViewInverse;
		}
		const Matrix& GetCameraViewProjInverse(uint32_t eyeIndex = 0) const
		{
			return REL::Module::IsVR() ? vr.CameraViewProjInverse[eyeIndex] : nonVR.CameraViewProjInverse;
		}
		const Matrix& GetCameraProjInverse(uint32_t eyeIndex = 0) const
		{
			return REL::Module::IsVR() ? vr.CameraProjInverse[eyeIndex] : nonVR.CameraProjInverse;
		}
		const float4& GetCameraPosAdjust(uint32_t eyeIndex = 0) const
		{
			return REL::Module::IsVR() ? vr.CameraPosAdjust[eyeIndex] : nonVR.CameraPosAdjust;
		}
		const float4& GetCameraPreviousPosAdjust(uint32_t eyeIndex = 0) const
		{
			return REL::Module::IsVR() ? vr.CameraPreviousPosAdjust[eyeIndex] : nonVR.CameraPreviousPosAdjust;
		}
		const float4& GetFrameParams() const
		{
			return REL::Module::IsVR() ? vr.FrameParams : nonVR.FrameParams;
		}
		const float4& GetDynamicResolutionParams1() const
		{
			return REL::Module::IsVR() ? vr.DynamicResolutionParams1 : nonVR.DynamicResolutionParams1;
		}
		const float4& GetDynamicResolutionParams2() const
		{
			return REL::Module::IsVR() ? vr.DynamicResolutionParams2 : nonVR.DynamicResolutionParams2;
		}
	};

	namespace game
	{
		extern RE::BSGraphics::RendererShadowState* shadowState;
		extern RE::BSGraphics::State* graphicsState;
		extern RE::BSGraphics::Renderer* renderer;
		extern RE::BSShaderManager::State* smState;
		extern RE::TES* tes;
		extern bool isVR;
		extern RE::MemoryManager* memoryManager;
		extern RE::INISettingCollection* iniSettingCollection;
		extern RE::INIPrefSettingCollection* iniPrefSettingCollection;
		extern RE::GameSettingCollection* gameSettingCollection;
		extern float* cameraNear;
		extern float* cameraFar;
		extern float* deltaTime;
		extern RE::BSUtilityShader* utilityShader;
		extern RE::PlayerCharacter* player;
		extern RE::PlayerCamera* playerCamera;
		extern RE::MenuTopicManager* menuTopicManager;
		extern RE::Sky* sky;
		extern RE::UI* ui;
		extern RE::Calendar* calendar;
		extern RE::ImageSpaceManager* imageSpaceManager;
		extern bool* bEnableVolumetricLighting;
		extern std::atomic<bool> quitGame;

		extern RE::BSGraphics::PixelShader** currentPixelShader;
		extern RE::BSGraphics::VertexShader** currentVertexShader;
		extern REX::TEnumSet<RE::BSGraphics::ShaderFlags, uint32_t>* stateUpdateFlags;

		extern RE::Setting* bEnableLandFade;
		extern RE::Setting* bShadowsOnGrass;
		extern RE::Setting* shadowMaskQuarter;
		extern REL::Relocation<ID3D11Buffer**> perFrame;
		extern REL::Relocation<RE::BSGraphics::BSShaderAccumulator**> currentAccumulator;

		extern D3D11_MAPPED_SUBRESOURCE* mappedFrameBuffer;
		extern FrameBufferCache frameBufferCached;
		/** @brief PerFrame as the world batches left it; frameBufferCached also holds screen-space and menu cameras. */
		extern FrameBufferCache worldFrameBufferCached;
		/** @brief State::frameCount when worldFrameBufferCached was captured. */
		extern uint32_t worldFrameBufferFrame;

		/** @brief This frame's world PerFrame, or frameBufferCached when no world was rendered this frame. */
		const FrameBufferCache& GetWorldFrameBuffer();

		extern int32_t* frameCounter;
		extern int* viewWidth;
		extern int* viewHeight;
		extern bool* drawStereo;
	}

	namespace rtti
	{
		extern REL::Relocation<const RE::NiRTTI*> NiIntegerExtraDataRTTI;
		extern REL::Relocation<const RE::NiRTTI*> BSLightingShaderPropertyRTTI;
		extern REL::Relocation<const RE::NiRTTI*> BSEffectShaderPropertyRTTI;
		extern REL::Relocation<const RE::NiRTTI*> BSWaterShaderPropertyRTTI;
		extern REL::Relocation<const RE::NiRTTI*> NiParticleSystemRTTI;
		extern REL::Relocation<const RE::NiRTTI*> NiBillboardNodeRTTI;
		extern REL::Relocation<const RE::NiRTTI*> NiAlphaPropertyRTTI;
		extern REL::Relocation<const RE::NiRTTI*> NiSourceTextureRTTI;
		extern REL::Relocation<const RE::NiRTTI*> BSGrassShaderPropertyRTTI;
		extern REL::Relocation<const RE::NiRTTI*> BSMultiStreamInstanceTriShapeRTTI;
	}

	extern State* state;
	extern Deferred* deferred;
	extern Menu* menu;
	extern SIE::ShaderCache* shaderCache;
	extern Profiler* profiler;
	extern TerrainHeightMap* terrainHeightMap;
	extern HiZPyramid* hiZPyramid;
	extern SceneSettingsManager* sceneSettingsManager;

	/** @brief Initializes core singletons (ShaderCache, State, Menu, Deferred). Called once at plugin load. */
	void OnInit();
	/** @brief Resolves runtime game pointers, RTTI relocations, and D3D device references. Called when the renderer is ready. */
	void ReInit();
	/** @brief Caches late-binding game singletons (player, sky, INI settings) after Skyrim's data files are loaded. */
	void OnDataLoaded();
	/** @brief Signals shader compilation to stop when the game window is closing. */
	void OnGameWindowClose();
	/**
	 * @brief Installs Detours hooks on the device context's Map/Unmap vtable slots to capture per-frame constant buffer data.
	 * @param a_context The D3D11 device context to hook.
	 */
	void InstallD3DHooks(ID3D11DeviceContext* a_context);
}
