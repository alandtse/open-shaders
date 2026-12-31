#pragma once

#include <DirectXMath.h>

#include "Buffer.h"
#include "RE/B/BSShadowDirectionalLight.h"
#include "RE/B/BSShadowLight.h"
#include "Utils/LazyShader.h"

#define ALBEDO RE::RENDER_TARGETS::kINDIRECT
#define SPECULAR RE::RENDER_TARGETS::kINDIRECT_DOWNSCALED
#define REFLECTANCE RE::RENDER_TARGETS::kRAWINDIRECT
#define NORMALROUGHNESS RE::RENDER_TARGETS::kRAWINDIRECT_DOWNSCALED
#define MASKS RE::RENDER_TARGETS::kRAWINDIRECT_PREVIOUS
#define MASKS2 RE::RENDER_TARGETS::kRAWINDIRECT_PREVIOUS_DOWNSCALED

class Deferred
{
public:
	/** @brief Gets the singleton instance. */
	static Deferred* GetSingleton()
	{
		static Deferred singleton;
		return &singleton;
	}

	struct alignas(16) DirectionalShadowLightData
	{
		float4x4 ShadowProj[2];
		float4x4 InvShadowProj[2];
		float2 EndSplitDistances;
		float2 StartSplitDistances;
		// Third sun cascade, which reaches past the two cascades above; Interior Sun samples its window entries.
		float DistantEndSplit;
		uint pad0[3];
		float4x4 DistantShadowProj;
	};
	STATIC_ASSERT_ALIGNAS_16(DirectionalShadowLightData);
	// Size guard catches silent layout drift between this and the HLSL mirror
	// in ShadowSampling.hlsli; any size change here corrupts every uploaded
	// directional shadow record so we want it to fail at compile time.
	// 5 float4x4 (Shadow + Inv + Distant) + 2 float4 (splits + distant split/pad).
	static_assert(sizeof(DirectionalShadowLightData) == 5 * sizeof(float4x4) + 2 * sizeof(float4),
		"DirectionalShadowLightData layout drifted from its HLSL mirrors in ShadowSampling.hlsli, "
		"UpdateProbesCS.hlsl, VolumetricFogLightScatteringCS.hlsl, LightScattering.cs.hlsl, and ApShadow.hlsli");
	// The sizeof guard above only catches drift that changes total size, not field order --
	// the two local struct copies below only depend on these leading fields staying in place.
	static_assert(offsetof(DirectionalShadowLightData, ShadowProj) == 0,
		"UpdateProbesCS.hlsl/VolumetricFogLightScatteringCS.hlsl mirror drifted: ShadowProj offset");
	static_assert(offsetof(DirectionalShadowLightData, InvShadowProj) == 2 * sizeof(float4x4),
		"UpdateProbesCS.hlsl/VolumetricFogLightScatteringCS.hlsl mirror drifted: InvShadowProj offset");
	static_assert(offsetof(DirectionalShadowLightData, EndSplitDistances) == 4 * sizeof(float4x4),
		"UpdateProbesCS.hlsl/VolumetricFogLightScatteringCS.hlsl mirror drifted: EndSplitDistances offset");
	static_assert(offsetof(DirectionalShadowLightData, StartSplitDistances) == 4 * sizeof(float4x4) + sizeof(float2),
		"UpdateProbesCS.hlsl/VolumetricFogLightScatteringCS.hlsl mirror drifted: StartSplitDistances offset");

	struct alignas(16) ShadowLightData
	{
		float4x4 ShadowProj;
		float4x4 InvShadowProj;
		float4 ShadowParam;
		/// Shadow atlas tile as UV transform: xy = tile scale, zw = tile
		/// offset in atlas UV space. x == 0 is the sentinel for "no atlas
		/// tile" -- the shader then samples the kSHADOWMAPS array slice, so
		/// zero-filled slots and mixed builds keep the array path.
		float4 AtlasRect;
		/// x = shadow fade-in blend [0,1] (0 = just gained a shadow, blend
		/// fully toward lit; 1 = fade complete, sample normally). yzw reserved.
		float4 FadeParam;
	};

	STATIC_ASSERT_ALIGNAS_16(ShadowLightData);
	// Same guard for the per-slot point/spot shadow record (LightLimitFix.hlsli).
	static_assert(sizeof(ShadowLightData) == 2 * sizeof(float4x4) + 3 * sizeof(float4),
		"ShadowLightData layout drifted from LightLimitFix.hlsli mirror");

	/** @brief Creates render targets, samplers, and the directional shadow structured buffer. */
	void SetupResources();

	/** @brief Runs feature reflection prepasses with render targets unbound. */
	void ReflectionsPrepasses();

	/** @brief Runs early feature prepasses and uploads shadow light data after shadow map rendering. */
	void EarlyPrepasses();

	/** @brief Begins deferred rendering by binding GBuffer targets and overriding blend states. */
	void StartDeferred();

	/** @brief Replaces engine blend states with deferred-compatible variants for GBuffer output. */
	void OverrideBlendStates();

	/** @brief Restores original forward blend states after deferred pass completes. */
	void ResetBlendStates();

	/** @brief Dispatches the deferred composite compute shader and post-deferred feature passes. */
	void DeferredPasses();

	/** @brief Ends deferred rendering, restores forward targets, and triggers DeferredPasses. */
	void EndDeferred();

	/**
	 * @brief Binds or unbinds Masks2 as render target 3 around a forward eye draw.
	 *
	 * Only the main scene pass binds it; a reflection or other off-screen pass leaves the slot alone and the
	 * shader's extra output is discarded. A false call restores the slot a true call replaced.
	 * @param a_bind True to bind Masks2, false to restore the previous slot.
	 */
	void SetForwardMasks2Target(bool a_bind);
	/** @brief True when a forward draw may write Masks2 through slot 3: a feature asked for it, in world, not in the deferred pass, and rendering to the main target. */
	bool ForwardMasks2Available() const;

	/**
	 * @brief Gives the forward hair draw the G-buffer Masks and Masks2 the deferred hair pass wrote.
	 * @details The forward hair pass only keeps pixels at the depth the deferred pass wrote, so the directional shadow
	 *          the deferred hair shader stored in Masks is the one for the surface the forward draw lights.
	 *          Called per draw because binding Masks2 as a render target drops its shader resource view.
	 */
	void BindForwardHairMasks();

	/** @brief Runs feature prepasses between StartDeferred and geometry rendering. */
	void PrepassPasses();

	/** @brief Releases cached composite compute shaders, forcing recompilation on next use. */
	void ClearShaderCache();

	/**
	 * @brief Gets or compiles the exterior deferred composite compute shader.
	 * @return Cached or freshly compiled compute shader with feature-dependent defines, or nullptr if compilation failed.
	 */
	ID3D11ComputeShader* GetComputeMainComposite();

	/**
	 * @brief Gets or compiles the interior deferred composite compute shader.
	 * @return Cached or freshly compiled compute shader with INTERIOR and feature-dependent defines, or nullptr if compilation failed.
	 */
	ID3D11ComputeShader* GetComputeMainCompositeInterior();

	/**
	 * @brief Uploads directional shadow parameters from BSShadowDirectionalLight to the t98 structured buffer.
	 *
	 * Reads cascade splits and world-to-shadow projections. Called during EarlyPrepasses
	 * once shadow maps have been rendered.
	 */
	void CopyShadowLightData();

	/** @brief Pixel shader slot of the directional shadow structured buffer written by CopyShadowLightData. */
	static constexpr uint32_t kDirectionalShadowLightsSlot = 98;

	/** @brief Binds the directional shadow structured buffer for a draw that runs with isolated context state. */
	void BindDirectionalShadowLights(ID3D11DeviceContext* a_context) const
	{
		ID3D11ShaderResourceView* lights = directionalShadowLights ? directionalShadowLights->srv.get() : nullptr;
		a_context->PSSetShaderResources(kDirectionalShadowLightsSlot, 1, &lights);
		a_context->CSSetShaderResources(kDirectionalShadowLightsSlot, 1, &lights);
	}

	/** @brief Retains the engine's directional shadow array for later medium passes. */
	void CaptureDirectionalShadowMap();

	/** @brief Returns the directional shadow array only with current-frame cascade data; in a sunlit interior without a shadow mask pass, the cascade depth itself. */
	ID3D11ShaderResourceView* GetDirectionalShadowMap() const;

	ID3D11BlendState* deferredBlendStates[7][2][13][2];
	ID3D11BlendState* forwardBlendStates[7][2][13][2];

	RE::RENDER_TARGET forwardRenderTargets[4];
	RE::RENDER_TARGET forwardMasks2Replaced = RE::RENDER_TARGET::kNONE;
	RE::BSGraphics::SetRenderTargetMode forwardMasks2ReplacedMode = RE::BSGraphics::SetRenderTargetMode::SRTM_NO_CLEAR;
	bool forwardMasks2Bound = false;
	/** @brief Whether any loaded feature wants forward eye draws to write the material category; refreshed each StartDeferred. */
	bool forwardMaterialCategoryRequested = false;

	Util::LazyShader<ID3D11ComputeShader> mainCompositeCS;
	Util::LazyShader<ID3D11ComputeShader> mainCompositeInteriorCS;
	bool mainCompositeSsgiSpecular = false;
	bool mainCompositeInteriorSsgiSpecular = false;
	bool postWaterHookInstalled = false;

	// Directional shadow structured buffer (t98): cascade splits and projections.
	Buffer* directionalShadowLights = nullptr;

	bool deferredPass = false;

	/// Set once DeferredPasses copies the finished opaque depth, cleared at frame start;
	/// Util::GetCurrentSceneDepthSRV returns that final depth while set.
	bool sceneDepthFinal = false;

	winrt::com_ptr<ID3D11SamplerState> linearSampler;
	winrt::com_ptr<ID3D11SamplerState> pointSampler;

private:
	winrt::com_ptr<ID3D11ShaderResourceView> directionalShadowMap;
	uint32_t directionalShadowMapFrame = UINT32_MAX;
	uint32_t directionalShadowDataFrame = UINT32_MAX;

	template <typename T>
	void SetShadowCascadeParameters(T& lightData, DirectionalShadowLightData& dd, const RE::BSShadowDirectionalLight& sun);

public:
	struct Hooks
	{
		struct PostWater_SetCamera
		{
			static void thunk(void* graphicsState, RE::NiCamera* camera, uint32_t flags);
			static inline REL::Relocation<decltype(thunk)> func;
		};
		static void InstallPostWaterHook();
		static void InstallShadowMapsHook(std::uintptr_t address);
		template <bool Notify>
		struct Main_RenderShadowMaps
		{
			static void thunk();
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct Main_RenderShadowmasks
		{
			static void thunk(bool a1);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		static void InstallDepthPrepassHook();

		struct Main_RenderWorld
		{
			static void thunk(bool a1);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct Main_RenderWorld_Start
		{
			static void thunk(RE::BSBatchRenderer* This, uint32_t StartRange, uint32_t EndRanges, uint32_t RenderFlags, int GeometryGroup);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct Main_RenderWorld_BlendedDecals
		{
			static void thunk(RE::BSShaderAccumulator* This, uint32_t RenderFlags);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct BSCubeMapCamera_RenderCubemap
		{
			static void thunk(RE::NiAVObject* camera, int faceMask, bool a3, bool clearScenes, bool a5);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct Main_RenderFirstPersonView
		{
			static void thunk(bool a1, bool a2);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct Main_RenderPlayerView_EndWorld
		{
			static void thunk(bool a1);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct Renderer_ResetState
		{
			static void thunk(void* This);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief Installs all deferred rendering hooks into the game's vtables and call sites. */
		static void Install()
		{
			InstallPostWaterHook();
			InstallDepthPrepassHook();
			if (globals::game::isVR)
				stl::write_vfunc<0x36, BSCubeMapCamera_RenderCubemap>(RE::VTABLE_BSCubeMapCamera[0]);
			else
				stl::write_vfunc<0x35, BSCubeMapCamera_RenderCubemap>(RE::VTABLE_BSCubeMapCamera[0]);

			const bool isAE1799 = REL::Module::IsAtLeast(REL::Version(1, 7, 99, 0));

			InstallShadowMapsHook(REL::RelocationID(35560, 36559).address() + REL::Relocate<std::uintptr_t>(0x2EC, isAE1799 ? 0x30A : 0x2EC, 0x248));

			stl::write_thunk_call<Main_RenderWorld>(REL::RelocationID(35560, 36559).address() + REL::Relocate<std::uintptr_t>(0x831, isAE1799 ? 0x85E : 0x841, 0x791));
			stl::write_thunk_call<Main_RenderWorld_Start>(REL::RelocationID(99938, 106583).address() + REL::Relocate(0x8E, 0x84));
			stl::write_thunk_call<Main_RenderWorld_BlendedDecals>(REL::RelocationID(99938, 106583).address() + REL::Relocate(0x319, 0x308, 0x321));

			if (!globals::game::isVR) {
				stl::write_thunk_call<Main_RenderFirstPersonView>(REL::RelocationID(35560, 36559).address() + REL::Relocate<std::uintptr_t>(0x944, isAE1799 ? 0x971 : 0x954));
				stl::write_thunk_call<Main_RenderPlayerView_EndWorld>(REL::RelocationID(35560, 36559).address() + REL::Relocate<std::uintptr_t>(0xA01, isAE1799 ? 0xA2C : 0xA0F));
			}

			stl::detour_thunk<Renderer_ResetState>(REL::RelocationID(75570, 77371));

			logger::debug("[Deferred] Installed hooks");
		}
	};
};
