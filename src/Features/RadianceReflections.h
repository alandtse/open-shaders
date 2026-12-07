#pragma once

#include "Buffer.h"
#include <atomic>

/// Cheap, stable specular reflections: one deterministic screen-space ray per half-resolution
/// pixel along the mirror direction, with roughness from a mipped radiance chain instead of
/// stochastic sampling, so no denoiser is needed. Hits fade by confidence into the cubemap the
/// composite already computes. Sits beside Screen Space Reflections: it reflects only while
/// that feature is off.
struct RadianceReflections : public Feature
{
	bool SupportsVR() override { return false; }
	std::string GetDisplayName() override { return T("feature.radiance_reflections.name", "Radiance Reflections"); }
	std::string_view GetShaderDefineName() override { return "RADIANCE_REFLECTIONS"; }
	bool HasShaderDefine(RE::BSShader::Type type) override { return type == RE::BSShader::Type::Water; }
	bool WantsDrawHook() const override { return true; }
	void OnDraw() override;
	void ClearWaterBindings();
	void GameLoaded() override;
	void OnSceneTransitionReset(bool) override;
	virtual inline std::string GetName() override { return "Radiance Reflections"; }
	virtual inline std::string GetShortName() override { return "RadianceReflections"; }
	virtual inline std::string_view GetCategory() const override { return FeatureCategories::kLighting; }
	virtual inline std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return {
			"Experimental low-cost reflections without a denoiser.",
			{
				"One stable ray per pixel, no noise or smearing",
				"Roughness from blurred scene mips",
				"Fades smoothly into cubemap reflections",
			}
		};
	}

	virtual void RestoreDefaultSettings() override;
	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;
	virtual void DrawSettings() override;
	virtual bool HasDebugSection() const override { return true; }
	virtual void DrawDebugSection() override;

	virtual void SetupResources() override;
	virtual void ClearShaderCache() override;

	/** @brief Traces this frame's reflections. Called from the deferred pass before the composite. */
	void Draw();

	/** @brief Keeps this frame's composited scene for the next frame's reflections. Called right after the deferred composite. */
	void CaptureScene(ID3D11ShaderResourceView* composited);

	/** @brief True when this frame's result reaches the composite: enabled, shaders compiled, and Screen Space Reflections off. */
	bool Reflects() const;

	/** @brief Full-resolution reflection (rgb) and confidence (a) for the deferred composite, or null when not reflecting this frame. */
	ID3D11ShaderResourceView* GetCompositeSRV() const;

	struct Settings
	{
		bool Enabled = false;          ///< Off by default while the feature is in alpha.
		float MaxDistance = 1500.0f;   ///< Longest reflection ray, game units.
		int StepCount = 16;            ///< Depth samples per ray before refinement; the main cost control.
		float Thickness = 20.0f;       ///< Assumed depth of surfaces seen on screen, game units.
		float RoughnessCutoff = 0.5f;  ///< Surfaces rougher than this keep the cubemap.
		float EdgeFade = 0.1f;         ///< Share of the screen, from each border, over which reflections fade out.
		float Strength = 1.0f;         ///< Multiplier on the traced reflection.
		float Occlusion = 1.0f;        ///< How much rays that hit the back of a surface darken the cubemap fallback.
		float Temporal = 0.85f;        ///< Share of last frame kept each frame by the denoiser; 0 turns its temporal step off.
		int SpatialPasses = 2;         ///< Edge-aware a-trous passes after the temporal step; 0 turns them off.
		bool Terrain = true;
		bool WaterTerrain = false;
		bool CaptureParallax = true;
		float TerrainDistance = 16384.0f;
		float TerrainRoughness = 0.35f;
		float TerrainStrength = 1.0f;
		int TerrainSteps = 24;
		bool WorldProbes = true;       ///< Radiance Cascades' world probes fill what the ray misses and surfaces too rough to trace.
	} settings;

private:
	static constexpr uint kRadianceMips = 6;  ///< Mirrors kRadianceMips in TraceCS.hlsl.

	struct alignas(16) PassCB
	{
		float NDCToViewMul[2];
		float NDCToViewAdd[2];
		uint WorkSize[2];
		float RcpWorkSize[2];
		float FullUVScale[2];
		float RcpTextureSize[2];
		float MaxDistance;
		uint StepCount;
		float Thickness;
		float RoughnessCutoff;
		float EdgeFade;
		float Strength;
		float OcclusionStrength;
		uint PrevSceneValid;
		float HistoryWeight;
		uint FrameIndex;
		uint SpatialStep;
		uint ProbeFlags;
		uint FarDims[3];
		float FarSky;
		float InteriorStrength;
		uint FarZenithEnabled;
		uint TerrainFlags;
		float TerrainDistance;
		float TerrainRoughness;
		float TerrainStrength;
		uint TerrainSteps;
		float FarBounce;
		int AlbedoOrigin[2];
		uint FullSize[2];
		float CaptureDelta[3];
		float CapturePadding;
	};
	static_assert(sizeof(PassCB) == 176, "RRPerPass layout must match HLSL");

	void CompileShaders();
	void AllocateResources(const D3D11_TEXTURE2D_DESC& mainDesc);
	void ReleaseResources();
	bool resourcesReady = false;
	// Water-specific constants at b9; t12/t13/t23/t24/t27/t28 are owned only while drawing water.
	struct alignas(16) WaterCB {
		uint flags;
		uint steps;
		float distance;
		float strength;
		int albedoOrigin[2];
		float farBounce;
		float padding;
		float captureDelta[3];
		float capturePadding;
	};
	static_assert(sizeof(WaterCB)==48);
	static constexpr uint kWaterSlots[6] = {12,13,23,24,27,28};
	winrt::com_ptr<ID3D11ShaderResourceView> waterBindings[6];
	winrt::com_ptr<ID3D11Buffer> waterBoundCB;
	winrt::com_ptr<ID3D11SamplerState> waterSamplers[2];
	bool waterSamplersBound = false;
	eastl::unique_ptr<ConstantBuffer> waterCB;
	WaterCB previousWaterCB{};
	bool waterCBValid = false;
	eastl::unique_ptr<Texture2D> terrainBounds;
	winrt::com_ptr<ID3D11ShaderResourceView> boundsSource;
	winrt::com_ptr<ID3D11ComputeShader> terrainBoundsCS;
	void UpdateTerrainBounds();
	bool GetCaptureSources(ID3D11ShaderResourceView*& position, ID3D11ShaderResourceView*& raw, float (&delta)[3]) const;
	bool allocationFailed = false;
	uint previousFrame = 0;
	uint previousFlags = 0;
	uint previousFullSize[2] = {};
	const void* previousWorld = nullptr;
	ID3D11ShaderResourceView* previousTerrain = nullptr;
	std::atomic_bool queuedHistoryReset = false;
	/// Builds the radiance and depth-moment mips from mip 0. Radiance falls back to GenerateMips if the tent shader failed.
	void BuildRadianceMips();
	/// Clamps settings read from disk or the menu into their valid ranges.
	void ValidateSettings();
	bool ShadersReady() const { return prepCS && traceCS && temporalCS && spatialCS && packCS && downsampleMomentsCS; }
	static constexpr int kMaxSpatialPasses = 3;

	eastl::unique_ptr<ConstantBuffer> passCB = nullptr;
	eastl::unique_ptr<Texture2D> texDepth[2] = { nullptr, nullptr };  ///< Half res view z; this frame and last.
	eastl::unique_ptr<Texture2D> texNormalRough = nullptr;  ///< Half res view normal and roughness.
	eastl::unique_ptr<Texture2D> texRadiance = nullptr;     ///< Half res lit radiance with a mip chain.
	winrt::com_ptr<ID3D11UnorderedAccessView> uavRadianceMips[kRadianceMips];  ///< One per mip, for the downsample.
	winrt::com_ptr<ID3D11ShaderResourceView> srvRadianceMips[kRadianceMips];   ///< One per mip, for the downsample.
	eastl::unique_ptr<Texture2D> texMoments = nullptr;  ///< Half res view z and z^2 with the radiance's mip chain, so the trace can tell what each radiance mip averaged.
	winrt::com_ptr<ID3D11UnorderedAccessView> uavMomentMips[kRadianceMips];  ///< One per mip, for the downsample.
	winrt::com_ptr<ID3D11ShaderResourceView> srvMomentMips[kRadianceMips];   ///< One per mip, for the downsample.
	eastl::unique_ptr<Texture2D> texReflection = nullptr;   ///< Half res traced reflection (premultiplied) and cubemap weight, this frame.
	eastl::unique_ptr<Texture2D> texHistory[2] = { nullptr, nullptr };   ///< Half res temporal accumulation; this frame and last.
	eastl::unique_ptr<Texture2D> texFiltered[2] = { nullptr, nullptr };  ///< Ping-pong targets of the spatial passes.
	eastl::unique_ptr<Texture2D> texTemporalSigma[2] = { nullptr, nullptr };  ///< Half res spread of the history over time (luminance, cubemap weight); this frame and last.
	int current = 0;  ///< Which of the history pairs is written this frame.
	bool hasHistory = false;
	eastl::unique_ptr<Texture2D> texSource[2];  // source kind + distance, or packed terrain world XY
	eastl::unique_ptr<Texture2D> texHitDist = nullptr;   ///< Half res ray length to the hit, this frame.
	eastl::unique_ptr<Texture2D> texPrevScene = nullptr; ///< Half res composited scene of last frame, linear (CaptureCS).
	bool prevSceneValid = false;  ///< Whether texPrevScene holds last frame's scene.
	bool drawnThisFrame = false;  ///< Draw ran since the last capture, so the pass constants are this frame's.
	eastl::unique_ptr<Texture2D> texPacked = nullptr;       ///< Full res reflection for the deferred composite.
	bool packedReady = false;
	winrt::com_ptr<ID3D11SamplerState> pointSampler = nullptr;
	winrt::com_ptr<ID3D11SamplerState> linearSampler = nullptr;
	winrt::com_ptr<ID3D11SamplerState> wrapSampler = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> prepCS = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> traceCS = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> temporalCS = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> spatialCS = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> packCS = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> downsampleCS = nullptr;         ///< Tent-filtered radiance mips; GenerateMips stands in when it fails to compile.
	winrt::com_ptr<ID3D11ComputeShader> downsampleMomentsCS = nullptr;  ///< The same tent over the depth moments; required.
	winrt::com_ptr<ID3D11ComputeShader> captureCS = nullptr;            ///< Optional: without it reflections show the lit diffuse target.
	uint outputSize[2] = { 0, 0 };
	uint captureSize[2] = { 0, 0 };  ///< Work grid of the frame last traced, for the capture.
};
