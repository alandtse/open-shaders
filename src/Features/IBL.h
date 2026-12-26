#pragma once

#include "Buffer.h"
#include "Utils/LazyShader.h"

struct IBL : Feature
{
public:
	virtual bool SupportsVR() override { return true; };
	virtual bool IsCore() const override { return true; };

	virtual inline std::string GetName() override { return "Image Based Lighting"; }
	virtual std::string GetDisplayName() override { return T("feature.ibl.name", "Image Based Lighting"); }
	virtual inline std::string GetShortName() override { return "ImageBasedLighting"; }
	virtual inline std::string_view GetShaderDefineName() override { return "IBL"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kLighting; }

	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.ibl.description", "Replaces the game's ambient lighting with physically-based IBL derived from cubemap spherical harmonics."),
			{ T("feature.ibl.key_feature_1", "Projects environment and sky cubemaps into spherical harmonics (SH) for irradiance"),
				T("feature.ibl.key_feature_2", "Dual IBL sources: environment cubemap (Dynamic Cubemaps) and Skyrim's native sky reflections cubemap"),
				T("feature.ibl.key_feature_3", "DALC brightness matching to keep IBL consistent with the game's ambient light levels"),
				T("feature.ibl.key_feature_4", "Configurable per-source intensity, saturation, fog mixing, and per-weather overrides"),
				T("feature.ibl.key_feature_5", "Static IBL fallback textures for out-of-world objects (e.g. inventory items)") } };
	};

	bool HasShaderDefine(RE::BSShader::Type) override { return true; };

	Texture2D* envIBLTexture = nullptr;
	Texture2D* skyIBLTexture = nullptr;
	Util::LazyShader<ID3D11ComputeShader> diffuseIBLCS;
	/**
	 * @brief Set by Prepass() when the diffuse IBL shader dispatched this frame; read by
	 * ReflectionsPrepass() so a failed compile doesn't bind stale/uninitialized
	 * envIBLTexture/skyIBLTexture as if they held valid dynamic lighting.
	 */
	bool dynamicIBLValid = false;

	virtual void RestoreDefaultSettings() override;
	/** @brief Draws the ImGui settings UI for IBL intensity, saturation, DALC, and fog options. */
	virtual void DrawSettings() override;

	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;
	/** @brief Binds IBL and static fallback textures as pixel shader resources for the reflections prepass. */
	virtual void ReflectionsPrepass() override;
	/** @brief Captures unshadowed radiance alongside the engine's reflection render. */
	std::function<void()> OnReflectionsRenderBegin() override;
	bool WantsRenderPassHook() const override { return true; }
	bool WantsDrawHook() const override { return true; }
	/** @brief Binds the ambient radiance target after the engine sets its draw state. */
	void OnDraw() override;
	/** @brief Restores the engine's targets after a reflection render pass. */
	std::function<void()> OnRenderPassBegin(const RE::BSRenderPass* a_pass) override;
	/** @brief Invalidates reflection radiance when the loaded scene changes. */
	void OnSceneTransitionReset(bool opening) override;
	/** @brief Reports reflection-capture readiness and shader validity. */
	json GetDiagnostics() override;
	/** @brief Projects environment and sky cubemaps into spherical harmonics and binds the resulting IBL textures. */
	virtual void Prepass() override;

	/** @brief The environment and sky IBL textures, or nulls when this frame has none. */
	std::array<ID3D11ShaderResourceView*, 2> GetDynamicTextures() const;
	/** @brief Binds the environment and sky IBL textures to the pixel shader, or nulls them when this frame has none. */
	void BindDynamicTextures(ID3D11DeviceContext* a_context);
	/** @brief Creates IBL textures, compiles the diffuse IBL compute shader, and loads static fallback cubemaps. */
	virtual void SetupResources() override;
	/** @brief Releases the cached diffuse IBL compute shader so it can be recompiled. */
	virtual void ClearShaderCache() override;

	struct Settings
	{
		uint EnableIBL = 0;
		uint PreserveFogLuminance = 0;
		uint UseStaticIBL = 1;
		float DALCAmount = 0.0f;
		float EnvIBLScale = 0.75f;
		float SkyIBLScale = 1.5f;
		float EnvIBLSaturation = 1.0f;
		float SkyIBLSaturation = 1.0f;
		float FogAmount = 0.0f;
		uint DALCMode = 0;  // 0: Luminance Ratio, 1: Color Ratio, 2: DALC + Sky, 3: DALC + Sky (Directional)
		bool DisableInInteriors = true;
		bool DisableInWorldMap = true;
		bool DisableInLoadingScreen = true;
		uint EnableReflectionFallback = 1;
		float ReflectionFallbackDistance = 1024.0f;
	} settings;

	struct alignas(16) PerFrame
	{
		uint EnableIBL;
		uint PreserveFogLuminance;
		uint UseStaticIBL;
		float DALCAmount;
		float EnvIBLScale;
		float SkyIBLScale;
		float EnvIBLSaturation;
		float SkyIBLSaturation;
		float FogAmount;
		uint DALCMode;
		uint EnableReflectionFallback;
		float ReflectionFallbackDistance;
		uint ENBSkyFalloff;
		float pad0;
		float pad1;
		float pad2;
	};
	STATIC_ASSERT_ALIGNAS_16(PerFrame);

	eastl::unique_ptr<Texture2D> staticDiffuseIBLTexture = nullptr;
	eastl::unique_ptr<Texture2D> staticSpecularIBLTexture = nullptr;

	/** @brief Builds the GPU constant-buffer data, forcing EnableIBL off when IsDisabledForCurrentScene(). */
	PerFrame GetCommonBufferData() const;
	/** @brief Returns true when IBL should be suppressed in the current scene for menus or interior cells. */
	bool IsDisabledForCurrentScene() const;
	/** @brief Returns whether exterior reflections supply a separate sky irradiance source. */
	bool UsesReflectionRadiance() const;
	/** @brief Requests exterior sky-lighting radiance and returns the best available ground probe for this frame. */
	ID3D11ShaderResourceView* RequestSkyRadiance();
	/** @brief Returns true when Effects 11 owns IBL (not handed off to CS) with its own image based lighting enabled, overriding these settings. */
	bool IsManagedByENB() const;
	/** @brief Returns the diffuse IBL spherical harmonics compute shader, compiling it on first use. */
	ID3D11ComputeShader* GetDiffuseIBLCS();

private:
	static constexpr UINT kRadianceTarget = D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT - 1;
	static constexpr UINT kCubeFaces = 6;
	static constexpr UINT kAllCubeFaces = (1u << kCubeFaces) - 1u;

	eastl::unique_ptr<Texture2D> reflectionRadiance;
	std::array<winrt::com_ptr<ID3D11RenderTargetView>, kCubeFaces> radianceViews;
	std::array<uint, 2> captureColorSpace{};
	UINT clearedFaces = 0;
	UINT validFaces = 0;
	std::optional<uint32_t> lastRadianceRequestFrame;
	bool capturingRadiance = false;
	bool captureFailed = false;
	bool captureTargetBound = false;
	ID3D11BlendState* boundRadianceBlend = nullptr;
	std::array<winrt::com_ptr<ID3D11RenderTargetView>, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> savedTargets;
	winrt::com_ptr<ID3D11DepthStencilView> savedDepth;
	winrt::com_ptr<ID3D11BlendState> savedBlend;
	std::array<float, 4> savedBlendFactor{};
	UINT savedSampleMask = 0;
	struct CaptureBlendState
	{
		winrt::com_ptr<ID3D11BlendState> source;
		winrt::com_ptr<ID3D11BlendState> capture;
	};
	std::unordered_map<ID3D11BlendState*, CaptureBlendState> captureBlendStates;

	void RestoreCaptureTargets();
};
