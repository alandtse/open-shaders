#pragma once

#include "PostProcessing/PostProcessFeature.h"

#include "PostProcessing/BokehResources.h"
#include "PostProcessing/Border.h"
#include "PostProcessing/CODBloom.h"
#include "PostProcessing/Camera.h"
#include "PostProcessing/CinematicCamera.h"
#include "PostProcessing/ColorGrading.h"
#include "PostProcessing/Composite.h"
#include "PostProcessing/DoF.h"
#include "PostProcessing/HistogramAutoExposure.h"
#include "PostProcessing/LensFlare.h"
#include "PostProcessing/LocalExposure.h"
#include "PostProcessing/MotionBlur.h"
#include "PostProcessing/PhysicalGlare.h"
#include "PostProcessing/PhysicalLens.h"
#include "PostProcessing/Vignette.h"
#include "Utils/LazyShader.h"

#include <chrono>
#include <map>
#include <optional>
#include <tuple>

struct PostProcessing : Feature
{
	static PostProcessing* GetSingleton()
	{
		static PostProcessing singleton;
		return &singleton;
	}

	struct alignas(16) PerFrame
	{
		uint DisableVanillaTonemapping = 0;
		uint pad[3]{};
	};
	static_assert(sizeof(PerFrame) == 16);

	virtual inline std::string GetName() override { return "Post Processing"; }
	virtual inline std::string GetDisplayName() override { return T("feature.post_processing.name", "Post Processing"); }
	virtual inline std::string GetShortName() override { return "PostProcessing"; }
	virtual inline std::string_view GetShaderDefineName() override { return "POSTPROCESS"; }
	virtual inline bool HasShaderDefine(RE::BSShader::Type t) override
	{
		return t == RE::BSShader::Type::ImageSpace;
	};
	virtual std::string_view GetCategory() const override { return FeatureCategories::kPostProcessing; }
	virtual bool SupportsVR() override { return true; }
	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return {
			T("feature.post_processing.description", "Post Processing provides advanced image effects and enhancements to improve the visual quality of the game."),
			{ T("feature.post_processing.key_feature_1", "Customizable post-processing effects"),
				T("feature.post_processing.key_feature_2", "Supports various presets for different visual styles"),
				T("feature.post_processing.key_feature_3", "Improves overall image quality and immersion"),
				T("feature.post_processing.key_feature_4", "Includes features like bloom, depth of field, and color grading") }
		};
	}

	virtual void DrawSettings() override;
	virtual bool HasDebugSection() const override { return true; }
	virtual void DrawDebugSection() override;

	/** @brief The effect whose settings page is open when it has debug views, or null (the debug tabs then show Post Processing only). */
	PostProcessFeature* GetOpenEffectWithDebug() const;

	/** @brief Draws the game's current image space values as cards (the Post Processing debug tab). */
	void DrawImageSpaceDebug();
	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;
	virtual void CollectPresetFiles(const json& a_settings, std::map<std::string, std::filesystem::path>& a_files) const override;
	/** @brief Exposes dedicated portable Baseline authoring and legacy migration. */
	PresetProvider* GetPresetProvider() override;
	virtual void RestoreDefaultSettings() override;
	/** @return true while viewing a pipeline subfeature. */
	virtual bool HasScopedDefaultSettings() const override;
	bool IsSettingsScopeTab() const override { return false; }
	/** Restores defaults for the entire feature or selected subfeature. */
	virtual void RestoreCurrentPageDefaultSettings() override;
	/** @return true while viewing a pipeline subfeature. */
	virtual bool HasScopedOverrideSettings() const override;
	/** Reapplies overrides for the entire feature or selected subfeature. */
	virtual bool ReapplyCurrentPageOverrideSettings() override;
	virtual std::vector<std::string> GetCurrentPageSettingKeys() const override;

	/** @brief Reports whether scene exposure is published and its luminance range and compensation. */
	virtual json GetDiagnostics() override;
	virtual void ApplyContextualDefaults(json& a_defaults) const override;

	/**
	 * @brief Whether Post Processing wants to replace the vanilla tonemap this frame.
	 *
	 * Queried by State::GetTonemapOwner() to arbitrate against Effects11.
	 */
	bool WantsTonemapOwnership() const;

	/**
	 * @brief Whether the sub-feature pipeline runs this frame: Post Processing mode and owner of the tonemap.
	 *
	 * Otherwise PreProcess draws no sub-features, so every other entry point must bail out too.
	 */
	bool IsPipelineRunning() const;

	/**
	 * @brief Builds the shared-buffer payload, masking flags the arbiter has revoked.
	 *
	 * DisableVanillaTonemapping is forced to 0 unless Post Processing actually owns the
	 * tonemap, so ISHDR and HDROutputCS do not assume a linear, already-tonemapped scene
	 * when another feature produced the image.
	 */
	PerFrame GetCommonBufferData() const;

	/** @brief Publishes Composite's auto exposure whenever the Post Processing pipeline runs. */
	virtual bool GetSceneExposure(SceneExposure& a_out) const override;

	/**
	 * @brief Whether Color Grading wants Pumbo AutoHDR this frame (SDR tonemapper + HDR Display).
	 */
	bool WantsAutoHDR() const;

	/// Settings loaded before the pipeline exists.
	json pendingSettings = {};

	void ProcessSettings(json& o_json);

	/// Sets each sub-feature's on/off state to the shipped default. Their values default to their
	/// Settings initializers, so this and RestoreDefaultSettings need no defaults file.
	void ApplyDefaultEnabledStates();

	/** @brief Creates every sub-feature at its shipped defaults, without GPU resources. */
	void BuildPipeline();

	enum class FeaturePipelineIndex : size_t
	{
		DoF,
		Vignette,
		LocalExposure,
		AutoExposure,
		MotionBlur,
		PhysicalGlare,
		CODBloom,
		LensFlare,
		PhysicalLens,
		Composite,
		ColorGrading,
		Camera,
		Border,
		COUNT
	};

	/** @brief Suppresses vanilla effects only when their Post Processing replacements can render. */
	void UpdateVanillaEffects(bool active);

	/// shared_ptr, not unique_ptr: see PostProcessFeature's weak_ptr callback contract.
	std::array<std::shared_ptr<PostProcessFeature>, static_cast<size_t>(FeaturePipelineIndex::COUNT)> pipeline;

	/** Identifies the Post Processing page targeted by scoped restoration. */
	enum class SettingsPage
	{
		Pipeline,        ///< Top-level pipeline controls.
		SubFeature,      ///< Settings for the selected pipeline feature.
		CinematicCamera  ///< Physical camera controls.
	};
	/** The visible page whose settings Restore Defaults changes. */
	SettingsPage activeSettingsPage = SettingsPage::Pipeline;
	/** Index of the pipeline feature shown on the subfeature page. */
	size_t activePipelineFeature = 0;

	BokehResources bokehResources;
	CinematicCamera::Controller cinematicCamera;

	/// Current physical camera overrides, or null while inactive.
	const CinematicCamera::PhysicalCameraState* GetActivePhysicalCameraState() const { return cinematicCamera.GetState(); }
	/// Controller shared by the linked post processing effects.
	CinematicCamera::Controller& GetCinematicCamera() { return cinematicCamera; }
	/// Fullscreen triangle shader used by raster post processing stages.
	ID3D11VertexShader* GetFullscreenVS() const { return fullscreenVS.get(); }
	/** @brief Texture description shared by effects at the post-processing input resolution. */
	D3D11_TEXTURE2D_DESC GetPipelineTextureDesc() const { return pipelineTextureDesc; }
	/** @brief Whether the pipeline processes a scene published by another feature instead of the engine target. */
	bool ProcessesProvidedInput() const { return inputProvider != nullptr; }

	using Gamut = PostProcessFeature::Gamut;
	struct alignas(16) CopyCB
	{
		Gamut inputGamut = Gamut::Rec709;
		Gamut outputGamut = Gamut::Rec709;
		float gamma = 1.0f;
		uint resample = 0;
		float scale = 1.0f;
	};

	template <typename T>
	T* GetPipelineFeature(FeaturePipelineIndex idx)
	{
		return static_cast<T*>(pipeline[static_cast<size_t>(idx)].get());
	}

	template <typename T>
	const T* GetPipelineFeature(FeaturePipelineIndex idx) const
	{
		return static_cast<const T*>(pipeline[static_cast<size_t>(idx)].get());
	}

	virtual void ClearShaderCache() override;

	virtual void SetupResources() override;
	virtual void Reset() override;
	/** @brief Restores the camera-owned FOV when post processing is disabled at runtime. */
	virtual void OnRuntimeDisabled() override { cinematicCamera.Update(false, 1.0f); }

	virtual void PostPostLoad() override;
	virtual void Prepass() override;

	/** @brief Runs the pipeline into a_output; returns the untouched scene target when ISHDR must tonemap it directly. */
	std::optional<RE::RENDER_TARGET> PreProcess(RE::RENDER_TARGET a_input, RE::RENDER_TARGET a_output);
	/** @brief Publishes the processed scene until the next pipeline invocation, frame reset, or resource setup. */
	ID3D11ShaderResourceView* GetPostProcessingOutput() const override { return postProcessingOutput; }
	void DrawBeforeUpscaling();
	void DrawFeature(PostProcessFeature& feature, PostProcessFeature::TextureInfo& lastTexColor);

	/// Render-thread scratch for the serial color chain, sized like input. The returned
	/// target differs from input, which must be the only chain texture still needed.
	Texture2D* GetColorTarget(ID3D11Texture2D* input, DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN);

	/////////////////////////////////////////////////////////////////////////////////

	bool bypass = false;
	bool isrefraction = false;

	struct ImageSpaceManager
	{
		RE::ImageSpaceData gameISData;
	};

	std::unique_ptr<ImageSpaceManager> imageSpaceManager = std::make_unique<ImageSpaceManager>();

	std::unique_ptr<Texture2D> texOutput;
	std::unique_ptr<ConstantBuffer> copyCB;
	winrt::com_ptr<ID3D11SamplerState> copySampler;
	bool copyShadersFailureLogged = false;
	Util::LazyShader<ID3D11VertexShader> fullscreenVS;
	Util::LazyShader<ID3D11PixelShader> copyPS;

	/////////////////////////////////////////////////////////////////////////////////

	// The shared tonemap hook arbitrates between this feature and Effects11.

	struct BSImagespaceShaderRefraction_SetupTechnique
	{
		static void thunk(RE::BSShader* a_shader, RE::BSShaderMaterial* a_material)
		{
			globals::features::postProcessing.isrefraction = true;
			func(a_shader, a_material);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

private:
	struct PipelineResources
	{
		decltype(pipeline) effects;
		std::unique_ptr<Texture2D> output;
		D3D11_TEXTURE2D_DESC desc{};
	} alternatePipeline;
	void CreatePipelineResources(bool fallback);
	void SwapPipelineResources();
	bool SelectPipelineResources(ID3D11Texture2D* texture);
	bool resourcesReady = false;
	bool IsPipelineReady() const { return resourcesReady && fullscreenVS && copyPS; }
	Feature* inputProvider = nullptr;
	D3D11_TEXTURE2D_DESC pipelineTextureDesc{};
	ID3D11ShaderResourceView* postProcessingOutput = nullptr;
	void DrawCopy(Texture2D& target, ID3D11Texture2D* source, ID3D11ShaderResourceView* srv, CopyCB conversion);
	void SaveActiveSettings(json& o_json);
	void CompileCopyShaders();
	bool ApplyPendingSettings();
	bool HasActivePipelineFeature() const;
	void RestorePipelineDefaultEnablement();
	struct RenderTargetCopy
	{
		ID3D11Texture2D* target;
		PostProcessFeature::TextureInfo source;
		Texture2D* scratch;
		CopyCB conversion;
	};

	std::optional<RenderTargetCopy> PrepareRenderTargetCopy(
		ID3D11Texture2D* target, PostProcessFeature::TextureInfo source, const CopyCB& conversion);
	void CopyToRenderTarget(const RenderTargetCopy& copy);
	/** @brief Tags the scene gamut, decoding gamma-space scene color into a scratch target when requested. */
	bool BeginLinearProcessing(PostProcessFeature::TextureInfo& texture, bool scene = true);
	Texture2D* GetColorTarget(ID3D11Texture2D* input, UINT width, UINT height, DXGI_FORMAT format);

	/** @brief Frees pooled color targets no pass has requested for a while, e.g. after an effect is turned off or the render size changes. */
	void ReleaseIdleColorTargets();

	std::vector<std::unique_ptr<Texture2D>> colorTargets;
	std::vector<uint32_t> colorTargetLastUse;  // frame each pooled target was last requested, parallel to colorTargets
	uint32_t colorTargetSerial = 0;            // keeps scratch target names unique after idle ones are freed
	std::map<std::tuple<UINT, UINT, DXGI_FORMAT, UINT>, std::chrono::steady_clock::time_point> colorTargetRetry;
};
