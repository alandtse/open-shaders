#pragma once

#include "Utils/LazyShader.h"

/** @brief Provides seamless depth-based blending between terrain and objects to eliminate harsh transitions. */
struct TerrainBlending : Feature
{
private:
	static constexpr std::string_view MOD_ID = "157076";

public:
	virtual inline std::string GetName() override { return "Terrain Blending"; }
	virtual std::string GetDisplayName() override { return T("feature.terrain_blending.name", "Terrain Blending"); }
	/** @brief Returns the short identifier name. */
	virtual inline std::string GetShortName() override { return "TerrainBlending"; }
	virtual inline std::string GetFeatureModLink() override { return MakeNexusModURL(MOD_ID); }
	virtual inline std::string_view GetShaderDefineName() override { return "TERRAIN_BLENDING"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kLandscapeAndTextures; }
	/** @brief Returns a description and list of key features for the UI summary. */
	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.terrain_blending.description", "Provides seamless blending between terrain and objects, eliminating harsh transitions where objects meet the ground for more natural-looking landscapes."),
			{ T("feature.terrain_blending.key_feature_1", "Seamless terrain-to-object blending transitions"),
				T("feature.terrain_blending.key_feature_2", "Advanced depth buffer manipulation for smooth integration"),
				T("feature.terrain_blending.key_feature_3", "Support for alternative terrain rendering modes"),
				T("feature.terrain_blending.key_feature_4", "Multi-pass rendering optimization for complex scenes"),
				T("feature.terrain_blending.key_feature_5", "Enhanced visual continuity in landscape interactions") } };
	};

	virtual inline bool HasShaderDefine(RE::BSShader::Type) override { return true; }
	virtual bool SupportsVR() override { return true; }

	struct Settings
	{
		uint32_t Enabled = true;
		uint32_t pad[3];
	};
	STATIC_ASSERT_ALIGNAS_16(Settings);

	Settings settings;

	/** @brief Draws the ImGui settings panel for Terrain Blending configuration. */
	virtual void DrawSettings() override;
	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;

	/** @brief Creates GPU resources including depth textures, blended depth buffers, and stencil states. */
	virtual void SetupResources() override;

	/** @brief Returns the terrain depth-offset vertex shader, compiling on first use, or nullptr if compilation failed. */
	ID3D11VertexShader* GetTerrainOffsetVertexShader();

	Util::LazyShader<ID3D11VertexShader> terrainOffsetVertexShader;

	/** @brief Returns the depth blend compute shader, compiling on first use, or nullptr if compilation failed. */
	ID3D11ComputeShader* GetDepthBlendShader();

	/** @brief Returns the depth merge compute shader, compiling on first use. */
	ID3D11ComputeShader* GetMergeDepthShader();

	/**
	 * @brief Merges depth written after BlendPrepassDepths into the blended depth textures.
	 * @note Unbinds render targets so main depth can be read as an SRV.
	 */
	void MergeSceneDepthIntoBlend();

	/** @brief True when NMN_DeformableTerrain is loaded; it tessellates terrain from clip depth, which offset or baked terrain draws lack. */
	static bool HasTessellationConflict();

	/** @brief Installs rendering hooks for depth and batch rendering after plugin load. */
	virtual void PostPostLoad() override;
	/** @brief Disables the vanilla land fade INI setting after game data is loaded. */
	virtual void DataLoaded() override;

	bool renderDepth = false;
	bool renderTerrainDepth = false;
	bool renderAltTerrain = false;

	/**
	 * True while Extended Materials' terrain virtual texture is active (TerrainVTActive), whether this feature is
	 * loaded and enabled or not: terrain passes are collected for its bake and drawn opaque, with no terrain depth pass or
	 * depth merge. With the toggle on, objects fade into the ground through the RVT instead of terrain fading over
	 * them by depth. Decided once a frame, at the depth prepass.
	 */
	bool useTerrainVT = false;

	/** @brief True when terrain fades over objects by depth, so the blended depth textures are current. */
	bool BlendsDepth() const { return loaded && settings.Enabled && !useTerrainVT; }

	RE::NiPoint3 averageEyePosition;

	struct RenderPass
	{
		RE::BSRenderPass* a_pass;
		uint32_t a_technique;
		bool a_alphaTest;
		uint32_t a_renderFlags;
		uint32_t cullMode;
	};

	/** Distance from the eye within which terrain gets a separate depth pass and can blend over objects. */
	static constexpr float kBlendDistance = 1024.0f;

	/**
	 * @brief True when a landscape pass lies within kBlendDistance of the eye, as its bounding sphere says.
	 * @note The depth prepass and the main pass both use this test, so they agree on which terrain can blend.
	 */
	bool IsNearTerrain(const RE::BSRenderPass* a_pass) const;

	/** @brief True when a pass's geometry belongs to an actor, loose item, container, movable static, furniture or door, which rest on the ground rather than grow out of it. */
	static bool RestsOnGround(const RE::BSRenderPass* a_pass);

	/** @brief True for a dynamic decal such as blood, unless it is drawn beside a solid shape of its own model, such as loose straw on a mound: it meets the ground as that shape does. */
	static bool IsLooseDecal(const RE::BSRenderPass* a_pass);

	std::vector<RenderPass> renderPasses;
	/** Landscape passes within kBlendDistance, drawn with alpha blending. */
	std::vector<RenderPass> terrainRenderPasses;
	/** Landscape passes beyond kBlendDistance. They have no separate terrain depth, so every pixel they draw
	 *  has blend alpha 1, and they are drawn without alpha blending to save the render-target reads. */
	std::vector<RenderPass> farTerrainRenderPasses;
	/** Frame the pass lists were collected in (State::frameCount). */
	uint passesFrame = 0;

	/** @brief Clears pass lists collected in an earlier frame: a world render that never reached the
	 *  terrain draw leaves them behind, and their geometry may have unloaded since (a cell change). */
	void DropStalePasses();

	/** @brief Applies terrain-specific vertex shader overrides and render target swaps during depth rendering. */
	void TerrainShaderHacks();

	/** @brief Clears the terrain depth stencil buffer to prepare for a new depth pass. */
	void ResetDepth();
	/** @brief Restores the original vertex shader and marks render targets dirty after terrain depth rendering. */
	void ResetTerrainDepth();
	/** @brief Blends the main and terrain depth buffers using a compute shader dispatch. */
	void BlendPrepassDepths();

	eastl::unique_ptr<Texture2D> blendedDepthTexture;
	eastl::unique_ptr<Texture2D> blendedDepthTexture16;
	eastl::unique_ptr<Texture2D> mainDepthCopy;  // R32_FLOAT snapshot written inline by DepthBlend CS, replaces CopyResource

	ID3D11ShaderResourceView* GetBlendedDepthSRV() const
	{
		if (blendedDepthTexture && blendedDepthTexture->srv)
			return blendedDepthTexture->srv.get();
		return nullptr;
	}

	winrt::com_ptr<ID3D11Texture2D> terrainDepthTexture;
	winrt::com_ptr<ID3D11ShaderResourceView> terrainDepthSRV;
	winrt::com_ptr<ID3D11DepthStencilView> terrainDepthDSV;

	winrt::com_ptr<ID3D11DepthStencilState> terrainDepthStencilState;

	ID3D11ShaderResourceView* depthSRVBackup = nullptr;
	ID3D11ShaderResourceView* prepassSRVBackup = nullptr;

	Util::LazyShader<ID3D11ComputeShader> depthBlendShader;
	Util::LazyShader<ID3D11ComputeShader> mergeDepthShader;

	/** @brief Releases all cached vertex and compute shaders for recompilation. */
	virtual void ClearShaderCache() override;

	/** @brief Executes deferred terrain and no-blend render passes with appropriate depth and alpha blending states. */
	void RenderTerrainBlendingPasses();
	void OnBeginTechnique(RE::BSShader* a_shader, uint32_t a_pixelDescriptor, uint32_t a_callerRva = 0);
	void OnShadowmaskPhaseEnd();
	void OnUtilitySetupGeometry(RE::BSShader* a_shader, RE::BSRenderPass* a_pass, uint32_t a_renderFlags, uint32_t a_callerRva = 0);
	void OnShaderPropertySetupGeometry(RE::BSShaderProperty* a_shaderProperty, RE::BSGeometry* a_geometry, bool a_result, uint32_t a_callerRva = 0);
	void OnSetDirtyStates(bool a_isCompute, uint32_t a_callerRva = 0);

	struct Hooks
	{
		struct Main_RenderDepth
		{
			static void thunk(bool a1, bool a2);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct Main_RenderShadowmasks
		{
			static void thunk(bool a1);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct BSBatchRenderer__RenderPassImmediately
		{
			static void thunk(RE::BSRenderPass* a_pass, uint32_t a_technique, bool a_alphaTest, uint32_t a_renderFlags);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct BSUtilityShader_SetupGeometry
		{
			static void thunk(RE::BSShader* a_shader, RE::BSRenderPass* a_pass, uint32_t a_renderFlags);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct BSShaderProperty_SetupGeometry
		{
			static bool thunk(RE::BSShaderProperty* a_shaderProperty, RE::BSGeometry* a_geometry);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct BSShader_BeginTechnique
		{
			static bool thunk(RE::BSShader* shader, uint32_t vertexDescriptor, uint32_t pixelDescriptor, bool skipPixelShader);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct BSGraphics_SetDirtyStates
		{
			static void thunk(bool isCompute);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** True once the hooks are in. Extended Materials also installs them when this feature is not loaded, so the
		 *  terrain virtual texture still gets its terrain passes; every blend path then also checks `loaded`. */
		static inline bool installed = false;

		static void Install()
		{
			if (installed)
				return;
			installed = true;

			// To know when we are rendering z-prepass depth vs shadows depth.
			const std::uintptr_t aeRenderDepthOffset = REL::Module::IsAtLeast(REL::Version(1, 7, 99, 0)) ? 0x3B3 : 0x395;
			stl::write_thunk_call<Main_RenderDepth>(REL::RelocationID(35560, 36559).address() + REL::Relocate<std::uintptr_t>(0x395, aeRenderDepthOffset, 0x2EE));

			// To know when shadowmask phase ends (for releasing engine hook overrides)
			stl::detour_thunk<Main_RenderShadowmasks>(REL::RelocationID(100422, 107140));

			// To manipulate the depth buffer write, depth testing, alpha blending
			stl::write_thunk_call<BSBatchRenderer__RenderPassImmediately>(REL::RelocationID(100852, 107642).address() + REL::Relocate(0x29E, 0x28F));

			// Engine path: late Utility setup hook so slot rebinding survives to draw.
			stl::write_vfunc<0x6, BSUtilityShader_SetupGeometry>(RE::VTABLE_BSUtilityShader[0]);

			// Engine path: even later material/property setup hook for final slot correction.
			stl::write_vfunc<0x27, BSShaderProperty_SetupGeometry>(RE::VTABLE_BSShaderProperty[0]);

			// Chained on top of Hooks.cpp's detours to intercept BeginTechnique/SetDirtyStates
			// for engine SRV slot override during the shadowmask phase.
			stl::detour_thunk<BSShader_BeginTechnique>(REL::RelocationID(101341, 108328));
			stl::detour_thunk<BSGraphics_SetDirtyStates>(REL::RelocationID(75580, 77386));

			logger::debug("[Terrain Blending] Installed hooks");
		}
	};
};
