#pragma once

#include <atomic>
#include <map>

#include "Buffer.h"
#include "HiZPyramid.h"
#include "Utils/AsyncShaderSet.h"
#include "Utils/LazyShader.h"

struct ScreenSpaceShadows : Feature
{
public:
	virtual inline std::string GetName() override { return "Screen Space Shadows"; }
	virtual std::string GetDisplayName() override { return T("feature.screen_space_shadows.name", "Screen Space Shadows"); }
	virtual inline std::string GetShortName() override { return "ScreenSpaceShadows"; }
	virtual inline std::string_view GetShaderDefineName() override { return "SCREEN_SPACE_SHADOWS"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kLighting; }

	/** @brief Returns a localized description and list of key features for the UI summary panel. */
	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.screen_space_shadows.description", "Screen Space Shadows enhances shadow quality by adding detailed contact shadows and improving shadow accuracy.\nThis technique adds fine-detail shadows that traditional shadow mapping might miss."),
			{ T("feature.screen_space_shadows.key_feature_1", "Enhanced contact shadows"),
				T("feature.screen_space_shadows.key_feature_2", "Improved shadow detail"),
				T("feature.screen_space_shadows.key_feature_3", "Better shadow accuracy"),
				T("feature.screen_space_shadows.key_feature_4", "Fine-scale shadow effects"),
				T("feature.screen_space_shadows.key_feature_5", "Configurable shadow contrast") } };
	}

	bool HasShaderDefine(RE::BSShader::Type shaderType) override;

	struct BendSettings
	{
		float SurfaceThickness = !globals::game::isVR ? 0.02f : 0.010f;
		float BilinearThreshold = 0.02f;
		float ShadowContrast = !globals::game::isVR ? 1.0f : 4.0f;
		uint Enable = 1;
		uint SampleCount = 1;
		uint EnableFoveated = 0;
		uint pad0[2];
	};

	BendSettings bendSettings;

	/** @brief Contact shadows for clustered local lights (the sun stays on Bend), traced for every significant light without accumulation over frames. */
	struct LocalContactSettings
	{
		bool LocalContactEnable = true;  ///< On by default.
		float LocalContactStrength = 1.0f;
	};

	LocalContactSettings localContact;

	struct alignas(16) LocalContactCB
	{
		float FullSize[2];
		float OutputSize[2];
		float Strength;
		uint32_t NearestDepthMips;
		uint32_t pad[2];
	};
	STATIC_ASSERT_ALIGNAS_16(LocalContactCB);

	ConstantBuffer* localContactCB = nullptr;
	std::unique_ptr<Texture2D> localContactFilled;   ///< Half-resolution result before the blur.
	std::unique_ptr<Texture2D> localContactBlurred;  ///< Blurred result read by lighting at t68.
	HiZPyramid nearestDepth{ true };                 ///< Lets the trace skip empty space without missing thin occluders.
	/** @brief The object a light belongs to (chandelier, brazier), which must not shadow what the light reaches. */
	struct LightFixture
	{
		RE::ObjectRefHandle ref;
		uint32_t nextSearchFrame = 0;
		uint32_t lastSeenFrame = 0;
	};
	std::unordered_map<RE::NiLight*, LightFixture> lightFixtures;
	std::unique_ptr<Buffer> lightFixtureSpheres;  ///< Per Light Limit Fix light: centre relative to the first eye and radius, 0 = none.

	winrt::com_ptr<ID3D11ComputeShader> localContactShader;
	winrt::com_ptr<ID3D11ComputeShader> localContactFillShader;
	winrt::com_ptr<ID3D11ComputeShader> localContactBlurShader;
	Util::AsyncShaderSet pendingLocalContactShader;
	std::atomic_bool localContactInvalidateRequested{ false };
	std::uint64_t localContactFailureGeneration = UINT64_MAX;  ///< Compile failure generation of the last queued compile; UINT64_MAX queues one now.

	/** @brief Uploads the bounding sphere of every light's fixture, looking for missing fixtures about once a second. */
	void UpdateLightFixtures();
	/** @brief Creates the half-resolution local contact textures. */
	void CreateLocalContactTextures();
	/** @brief True once the trace, fill and blur shaders are ready; queues their compile if missing. False while compiling or after a failed compile (the pass then stays off). */
	bool LocalContactShadersReady();
	/**
	 * @brief Traces and blurs local-light contact shadows. Needs Light Limit Fix.
	 * @return False when the pass could not run; the caller then leaves t68 unbound so lighting skips it.
	 */
	bool DrawLocalContactShadows();

	struct alignas(16) RaymarchCB
	{
		// Runtime data returned from BuildDispatchList():
		float LightCoordinate[4];  // Values stored in DispatchList::LightCoordinate_Shader by BuildDispatchList()
		int WaveOffset[2];         // Values stored in DispatchData::WaveOffset_Shader by BuildDispatchList()

		// Renderer Specific Values:
		float FarDepthValue;   // Set to the Depth Buffer Value for the far clip plane, as determined by renderer projection matrix setup (typically 0).
		float NearDepthValue;  // Set to the Depth Buffer Value for the near clip plane, as determined by renderer projection matrix setup (typically 1).

		// Sampling data:
		float InvDepthTextureSize[2];  // Inverse of the texture dimensions for 'DepthTexture' (used to convert from pixel coordinates to UVs)
									   // If 'PointBorderSampler' is an Unnormalized sampler, then this value can be hard-coded to 1.
									   // The 'USE_HALF_PIXEL_OFFSET' macro might need to be defined if sampling at exact pixel coordinates isn't precise (e.g., if odd patterns appear in the shadow).

		float2 DynamicRes;
		float FoveatedData0[4];         // x=centerScale, y=centerFeather, z=centerHorizontalScale, w=enabled
		float FoveatedCenterOffset[4];  // xy=current eye's center offset (selected per-eye at dispatch), zw=padding

		BendSettings settings;
		float2 nativeEndSplitDistances{};
		uint32_t limitToNativeShadows = 0;
		uint32_t padding = 0;
	};
	STATIC_ASSERT_ALIGNAS_16(RaymarchCB);
	static_assert(sizeof(RaymarchCB) == 128);

	bool enableStereoSync = true;

	struct alignas(16) StereoSyncCB
	{
		float FrameDim[2];
		float RcpFrameDim[2];
		float DispatchBase[2];
		float DispatchExtent[2];
		float FoveatedData0[4];  // x=centerScale, y=centerFeather, z=centerHorizontalScale, w=enabled
		float FoveatedCenterOffset[4];
	};
	STATIC_ASSERT_ALIGNAS_16(StereoSyncCB);

	ID3D11SamplerState* pointBorderSampler = nullptr;

	ConstantBuffer* raymarchCB = nullptr;
	std::map<uint, winrt::com_ptr<ID3D11ComputeShader>> raymarchShaders;
	std::map<uint, winrt::com_ptr<ID3D11ComputeShader>> raymarchRightShaders;
	std::map<uint, std::string> raymarchSampleCountText;  // never cleared: queued compiles hold its pointers
	Util::AsyncShaderSet pendingRaymarchShaders;
	std::atomic_bool raymarchInvalidateRequested{ false };    ///< Set by ClearShaderCache, which the file watcher calls off the render thread.
	std::atomic_bool stereoSyncInvalidateRequested{ false };  ///< Same, for stereoSyncCS.
	std::uint64_t raymarchFailureGeneration = 0;              ///< Compile failure generation at which failed variants were last retried.

	Texture2D* screenSpaceShadowsTexture = nullptr;

	// VR stereo sync resources
	Texture2D* stereoSyncCopyTex = nullptr;
	ConstantBuffer* stereoSyncCB = nullptr;
	Util::LazyShader<ID3D11ComputeShader> stereoSyncCS;

	/** @brief Creates the raymarch constant buffer, point border sampler, and shadow output texture. */
	virtual void SetupResources() override;

	/** @brief Draws the ImGui settings UI for screen-space shadow configuration. */
	virtual void DrawSettings() override;
	virtual void DrawPerformanceSettings() override;
	/// @brief DrawPerformanceSettings() only draws the stereo sync toggle.
	bool PerformanceSectionRequiresVR() const override { return true; }
	std::string GetPerformanceSectionLabel() override { return GetDisplayName(); }
	int GetPerformanceOrder() const override { return 30; }
	virtual void ApplyPerformanceProfile(PerfProfile profile) override;
	bool MatchesPerformanceProfile(PerfProfile profile) const override;
	/// @brief Surfaces the FOV Screen Space Shadows toggle in the Performance hub, mirroring
	/// the SSS panel's own control.
	void DrawPerformancePresets() override;
	/// @brief Renders the VR stereo sync toggle. Shared by the SSS panel and
	/// the Performance hub. VR-only; caller guards on isVR.
	void DrawStereoToggles();
	/// @brief Renders the FOV Screen Space Shadows checkbox + tooltip + unavailable-reason
	/// line. Shared by the SSS panel and the Performance hub. VR-only; caller guards on isVR.
	void DrawFoveatedToggle();

	/** @brief Requests that every raymarch variant be dropped and recompiled; the render thread acts on it in GetComputeRaymarch. */
	virtual void ClearShaderCache() override;
	/** @brief Drops every raymarch variant and cancels queued compiles. Render thread only. */
	void InvalidateRaymarchShaders();
	/** @brief Calculates the resolution-scaled and quantized sample count for the raymarch shader. */
	uint GetScaledSampleCount();
	/**
	 * @brief Returns the raymarch variant for the current sample count, queueing it on the shader pool if missing.
	 * @return The variant, the closest ready one while it compiles, or nullptr before any is ready.
	 */
	ID3D11ComputeShader* GetComputeRaymarch();
	ID3D11ComputeShader* GetComputeRaymarchRight();

private:
	ID3D11ComputeShader* GetComputeRaymarchVariant(bool a_right);

public:
	/** @brief Clears the shadow texture and dispatches shadow ray marching if conditions are met. Runs after every feature's Prepass. */
	virtual void PostPrepass() override;

	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;

	/** @brief Dispatches the Bend SSS compute shader to generate screen-space contact shadows. */
	void DrawShadows();
	void DrawStereoSync();

	virtual void RestoreDefaultSettings() override;

	virtual bool SupportsVR() override { return true; };
};
