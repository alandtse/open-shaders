#pragma once

#include "Buffer.h"

#include <atomic>

/// Experimental hybrid GI built on radiance cascades. A screen-space near layer handles
/// contact light and AO; off-screen and distant light comes from a radiance cache on
/// Skylighting's probe grid outdoors, or from sparse hashed probes indoors.
struct RadianceCascades : public Feature
{
	bool SupportsVR() override { return false; }
	virtual inline std::string GetName() override { return "Radiance Cascades GI"; }
	std::string GetDisplayName() override { return T("feature.radiance_cascades.name", "Radiance Cascades GI"); }
	virtual inline std::string GetShortName() override { return "RadianceCascades"; }
	virtual inline std::string_view GetCategory() const override { return FeatureCategories::kLighting; }
	virtual inline std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return {
			T("feature.radiance_cascades.description", "Experimental indirect lighting and ambient occlusion from radiance cascades."),
			{
				T("feature.radiance_cascades.key_feature_1", "Screen-space cascades for nearby light and contact shadowing"),
				T("feature.radiance_cascades.key_feature_2", "Distant light from Skylighting's probes outdoors"),
				T("feature.radiance_cascades.key_feature_3", "Sparse world-space probes indoors"),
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
	void GameLoaded() override;
	void OnSceneTransitionReset(bool opening) override;

	/** @brief Optional exterior probe resources supplied by the deferred pass for this draw only. */
	struct SkylightingInputs
	{
		ID3D11ShaderResourceView* probes = nullptr;
		ID3D11ShaderResourceView* shadows = nullptr;
		ID3D11ShaderResourceView* zenithDepth = nullptr;
		ID3D11ShaderResourceView* coverage = nullptr;
		uint dimensions[3] = {};
	};
	/** @brief Runs the GI layers after Screen Space GI. */
	void Draw(bool ssgiActive, const SkylightingInputs& skylighting);

	/** @brief Irradiance (rgb) and ambient visibility (a), or nullptr when the feature is off. */
	ID3D11ShaderResourceView* GetOutputSRV() const;

	/** @brief True when this frame's result lights the scene: enabled, Light the Scene on, and Screen Space GI off (the two do not run together). */
	bool LightsScene() const;

	/** @brief Full-resolution irradiance (rgb) and AO (a) for the deferred composite, or null when not lighting the scene this frame. */
	ID3D11ShaderResourceView* GetCompositeSRV() const;

	/// Resolution of the exterior radiance cache, relative to Skylighting's grid.
	enum ExteriorResolution : int
	{
		kExteriorHalf = 0,
		kExteriorQuarter = 1,
		kExteriorResolutionCount = 2,
	};

	struct Settings
	{
		bool Enabled = false;                    ///< Off by default while the feature is in alpha.
		int ExteriorResolution = kExteriorHalf;  ///< ExteriorResolution: half or quarter of Skylighting's grid per axis.
		int CascadeCount = 4;                    ///< Screen-space cascades; each reaches four times further than the last.
		float BaseInterval = 32.0f;               ///< Ray length of cascade 0, in half-resolution pixels.
		int StepCount = 2;                       ///< Depth samples per ray interval.
		float Thickness = 1.0f;                 ///< Assumed depth of surfaces seen on screen, game units.
		float Strength = 0.51f;                   ///< Multiplier on the gathered light.
		int AOCascades = 3;                      ///< Cascades whose occlusion counts toward AO; more gives broader, darker AO.
		bool LightScene = true;                  ///< Apply this result's light and AO in the deferred composite.
		float Temporal = 0.85f;                  ///< Share of last frame kept each frame; averages out the probe jitter.
		bool FarLayer = true;                    ///< Outdoor far layer on Skylighting's grid; needs Skylighting.
		float FarBounce = 0.01f;                  ///< Albedo assumed for surfaces around each far cell.
		bool InteriorLayer = true;               ///< Interior layer: world-space surface cache and probe clipmap.
		float InteriorStrength = 1.0f;           ///< Multiplier on interior-layer light.
		float InteriorBlend = 0.2f;              ///< Share of a probe replaced per update; lower is steadier, higher reacts faster.
		float FarSky = 0.0f;                     ///< Sky light in the far layer; leave at 0 while the game's ambient is kept.
	} settings;

private:
	static constexpr uint kProbeSpacing0 = 2;  ///< Work pixels between cascade-0 probes.
	static constexpr uint kTile0 = 2;          ///< Cascade 0 traces 2x2 = 4 directions per probe.
	static constexpr int kMaxCascades = 6;

	struct alignas(16) PassCB
	{
		float NDCToViewMul[2];
		float NDCToViewAdd[2];
		uint WorkSize[2];
		float RcpWorkSize[2];
		float FullUVScale[2];
		uint CascadeIndex;
		uint CascadeCount;
		uint ProbeSpacing;
		uint TileSize;
		float IntervalStart;
		float IntervalLength;
		uint StepCount;
		float Thickness;
		float Strength;
		uint AOCascades;
		uint ParentProbes[2];
		uint FrameIndex;
		float HistoryWeight;
		float ProbeJitter[2];
		float DirectionOffset;
		float _pad1;
		float RcpTextureSize[2];
		float _pad2[2];
		uint FarDims[3];
		uint FarEnabled;
		float FarBounce;
		float FarSky;
		uint FarZenithEnabled;
		uint FarCoverageEnabled;
		int InteriorBase[3];
		uint InteriorEnabled;
		float InteriorStrength;
		float InteriorBlend;
		uint InteriorReset;
		float _pad4;
		uint FullSize[2];  // exact active full-resolution extent
		uint _pad5[2];
	};
	static_assert(sizeof(PassCB) % 16 == 0, "PassCB must be 16-byte aligned");

	void CompileShaders();
	void ReleaseResources();
	bool EnsureResources();
	/// Clamps settings read from disk or the menu into their valid ranges.
	void ValidateSettings();
	bool ShadersReady() const { return prepCS && cascadeCS && resolveCS && packCS; }
	/// (Re)creates the far-layer texture for the chosen resolution; no-op when it already matches.
	void SetupFarResources(const SkylightingInputs& skylighting);
	/// Whether the far layer can be built this frame: enabled, outdoors, with Skylighting's probes.
	bool FarLayerActive() const;
	/// Creates the interior layer's cache buffers, probe records and face textures.
	void SetupInteriorResources();
	/// Whether the interior layer runs this frame: enabled, indoors, shaders compiled.
	bool InteriorLayerActive() const;
	/// Ages, fills and gathers the interior layer; call before the resolve.
	void DrawInterior(PassCB& cb);

	eastl::unique_ptr<ConstantBuffer> passCB = nullptr;
	eastl::unique_ptr<Texture2D> texDepthNormal[2] = { nullptr, nullptr };  ///< Half res view z and normal; this frame and last.
	eastl::unique_ptr<Texture2D> texRadiance = nullptr;      ///< Half res lit radiance with a mip chain.
	winrt::com_ptr<ID3D11UnorderedAccessView> uavRadianceMip0 = nullptr;
	eastl::unique_ptr<Texture2D> texCascade[2] = { nullptr, nullptr };  ///< Ping-pong merged cascades.
	eastl::unique_ptr<Texture2D> texIrradianceAO[2] = { nullptr, nullptr };  ///< Half res near-layer output; this frame and last.
	eastl::unique_ptr<Texture2D> texPacked = nullptr;  ///< Full res irradiance + AO for the deferred composite.
	int current = 0;  ///< Which of the history pairs is written this frame.
	bool hasHistory = false;
	bool resourcesReady = false;
	std::atomic_bool queuedHistoryReset{ true };
	bool ssgiActive = false;
	bool skyAvailable = false;
	bool previousInterior = false;
	bool previousFarActive = false;
	bool previousFarZenithActive = false;
	bool previousFarCoverageActive = false;
	bool previousInteriorActive = false;
	bool allocationFailed = false;
	uint previousWorkSize[2] = {};
	uint previousFullSize[2] = {};
	uint previousFrame = 0;
	bool packedReady = false;
	winrt::com_ptr<ID3D11SamplerState> pointSampler = nullptr;
	winrt::com_ptr<ID3D11SamplerState> linearSampler = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> prepCS = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> cascadeCS = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> resolveCS = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> packCS = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> farCS = nullptr;
	eastl::unique_ptr<Texture3D> texFar = nullptr;  ///< Far layer ambient cubes, six faces stacked along z.
	uint farDims[3] = { 0, 0, 0 };

	// Interior layer; sizes mirror Interior.hlsli.
	static constexpr uint kInteriorCacheLevels = 3;
	static constexpr uint kInteriorCacheSlots = 1u << 15;
	static constexpr uint kInteriorProbeDim = 32;
	static constexpr float kInteriorProbeSpacing = 64.0f;
	eastl::unique_ptr<StructuredBuffer> interiorKeys = nullptr;
	eastl::unique_ptr<StructuredBuffer> interiorAccums = nullptr;
	eastl::unique_ptr<StructuredBuffer> interiorEntries = nullptr;
	eastl::unique_ptr<StructuredBuffer> interiorProbes = nullptr;
	eastl::unique_ptr<Texture3D> interiorFaces[6];
	winrt::com_ptr<ID3D11SamplerState> wrapSampler = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> interiorAgeCS = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> interiorInjectCS = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> interiorProbeCS = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> interiorPublishCS = nullptr;
	const void* interiorOwner = nullptr;  ///< Interior cell (or no-sky worldspace) the caches were filled in; a change resets them.
	bool interiorNeedsReset = true;
	uint outputSize[2] = { 0, 0 };
	uint cascadeTexSize[2] = { 0, 0 };
};
