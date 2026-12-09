#pragma once

#include "Buffer.h"
#include "Utils/EnvironmentLightingInputs.h"

#include <atomic>

/// Hybrid GI built on radiance cascades. A screen-space near layer handles
/// contact light and AO; off-screen and distant light comes from a radiance cache on
/// Skylighting's probe grid outdoors, or from probes tracing a hashed surface cache indoors.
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
	void RegisterUxActions() override;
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
		ID3D11ShaderResourceView* sunTransmittance = nullptr;
	};
	using ProbeSources = EnvironmentLighting::ProbeSources;
	const ProbeSources& GetProbeSources() const { return probeSources; }
	/** @brief Runs the GI layers after Screen Space GI. */
	void Draw(bool ssgiActive, const SkylightingInputs& skylighting);

	/** @brief Irradiance (rgb) and ambient visibility (a), or nullptr when the feature is off. */
	ID3D11ShaderResourceView* GetOutputSRV() const;

	/** @brief True when this frame's result lights the scene: enabled, Light the Scene on, and Screen Space GI off (the two do not run together). */
	bool LightsScene() const;

	/** @brief Full-resolution irradiance (rgb) and AO (a) for the deferred composite, or null when not lighting the scene this frame. */
	ID3D11ShaderResourceView* GetCompositeSRV() const;

	/** @brief Full-resolution traced ambient visibility, if active. */
	ID3D11ShaderResourceView* GetCompositeAmbientSRV() const;
	ID3D11Buffer* GetCompositeConstants() const;

	/// Mirrors the RC-only composite constant buffer.
	struct CommonBufferData
	{
		uint ReplaceAmbient;  ///< 1 while the composite replaces the game's ambient this frame.
		float AmbientKept;    ///< Share of the game's ambient the composite leaves in place.
		uint FullSize[2];     ///< Active RC output extent for depth-aware skin filtering.
	};

	/** @brief Settings the deferred composite reads from the shared feature buffer. */
	CommonBufferData GetCommonBufferData() const;

	/// Resolution of the exterior radiance cache, relative to Skylighting's grid.
	enum ExteriorResolution : int
	{
		kExteriorHalf = 0,
		kExteriorQuarter = 1,
		kExteriorResolutionCount = 2,
	};

	/// Where the ambient occlusion comes from.
	enum AOSource : int
	{
		kAOCascades = 0,  ///< By-product of the cascade trace, half resolution.
		kAOTraced = 1,    ///< CORTAO: circular occluders ray traced per pixel at full resolution.
		kAOSourceCount = 2,
	};

	/// Depth samples per pixel of the traced AO; one shader permutation each.
	enum AOQuality : int
	{
		kAOQualityLow = 0,
		kAOQualityMedium = 1,
		kAOQualityHigh = 2,
		kAOQualityUltra = 3,
		kAOQualityCount = 4,
	};

	struct Settings
	{
		bool Enabled = false;
		int ExteriorResolution = kExteriorHalf;  ///< ExteriorResolution: half or quarter of Skylighting's grid per axis.
		int CascadeCount = 4;                    ///< Screen-space cascades; each reaches four times further than the last.
		float BaseInterval = 32.0f;              ///< Ray length of cascade 0, in half-resolution pixels.
		int StepCount = 2;                       ///< Depth samples per ray interval.
		float Thickness = 1.0f;                  ///< Assumed depth of surfaces seen on screen, game units.
		float Strength = 1.0f;                   ///< Indirect Lighting: multiplier on all gathered light; 1 is one physical bounce.
		int AOCascades = 3;                      ///< Cascades whose occlusion counts toward AO; more gives broader, darker AO.
		float AOPower = 1.0f;
		int AOSource = kAOTraced;            ///< AOSource; falls back to the cascades when the traced AO cannot run.
		int AOQuality = kAOQualityMedium;    ///< AOQuality of the traced AO.
		float AORadius = 150.0f;             ///< Distance past which a surface no longer darkens the AO, game units.
		bool LightScene = true;              ///< Apply this result's light and AO in the deferred composite.
		float Temporal = 0.9f;               ///< Share of last frame kept each frame; averages out the probe jitter.
		bool FarLayer = true;                ///< Outdoor far layer on Skylighting's grid; needs Skylighting.
		float FarBounce = 0.2f;              ///< Albedo assumed for the surfaces the far layer bounces sunlight from.
		bool InteriorLayer = true;           ///< Interior layer: world-space surface cache and probe clipmap.
		float InteriorStrength = 1.0f;       ///< Multiplier on interior-layer light.
		float InteriorBlend = 0.2f;          ///< Share of a probe replaced per update (applied per cycle of eight updates); lower is steadier, higher reacts faster.
		float InteriorScreenReach = 256.0f;  ///< Indoors, distance in game units past which screen rays leave light to the probes; 0 = whole screen.
		float InteriorAmbientBounce = 0.0f;  ///< Share of the game's ambient term that bounces indoors.
		float FarSky = 0.01f;                ///< Sky light in the far layer; leave at 0 while the game's ambient is kept.
		bool FarMeasureAlbedo = true;        ///< Off-screen bounce takes the average albedo on screen; FarBounce is the fallback.
		float TracedAmbient = 1.0f;          ///< Share of the ambient's occlusion taken from the environment traced through the cascades; 0 keeps plain AO.
		bool ReplaceAmbient = false;         ///< The game's flat ambient gives way to the traced light, down to the kept shares below.
		float InteriorAmbient = 0.25f;       ///< Share of the game's ambient left indoors under ReplaceAmbient.
		float ExteriorAmbient = 1.0f;        ///< Share of the game's ambient left outdoors under ReplaceAmbient; FarSky returns the sky through the far layer.
		float MultiBounce = 0.5f;            ///< Share of last frame's indirect light that bounces again.
	} settings;

private:
	ProbeSources probeSources{};
	static constexpr uint kProbeSpacing0 = 2;  ///< Work pixels between cascade-0 probes.
	static constexpr uint kTile0 = 2;          ///< Cascade 0 traces 2x2 = 4 directions per probe.
	static constexpr int kMaxCascades = 6;
	static constexpr int kAlbedoCells = 256;         ///< Albedo map cells per axis; mirrors Common.hlsli, a power of two.
	static constexpr float kAlbedoCellSize = 64.0f;  ///< Game units per albedo map cell; mirrors Common.hlsli.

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
		float AOPower;
		float RcpTextureSize[2];
		uint FullSize[2];
		uint FarDims[3];
		uint FarEnabled;
		float FarBounce;
		float FarSky;
		float AORadius;
		float AmbientAmount;
		int InteriorBase[3];
		uint InteriorEnabled;
		float InteriorStrength;
		float InteriorBlend;
		uint InteriorReset;
		float AmbientBounce;
		uint EnvFlags;
		float MultiBounce;
		uint DetailAO;
		float DetailAOHistory;
		uint TerrainBound;
		uint MeasureAlbedo;
		float TerrainHeightRange[2];
		float InteriorReach;
		uint FarZenithEnabled;
		uint FarCoverageEnabled;
		uint _padInterior;
		int AlbedoOrigin[2];
		int AlbedoPrevOrigin[2];
	};
	static_assert(sizeof(PassCB) == 256, "PassCB must match RCPerPass");

	void CompileShaders();
	/// Clamps settings read from disk or the menu into their valid ranges.
	void ValidateSettings();
	void ReleaseResources();
	bool EnsureResources();
	bool ShadersReady() const { return prepCS && cascadeCS && resolveCS && packCS; }
	/// Whether the albedo map's shaders compiled, so the measured bounce albedo can be kept per world cell.
	bool AlbedoMapReady() const { return albedoSplatCS && albedoMapCS && texAlbedoSplat; }
	/// Builds the radiance mip chain: tent-filtered when the downsample shader compiled, else GenerateMips.
	void BuildRadianceMips();
	/// (Re)creates the far-layer texture for the chosen resolution; no-op when it already matches.
	void SetupFarResources(const SkylightingInputs& skylighting);
	/// Whether the far layer can be built this frame: enabled, outdoors, with Skylighting's probes.
	bool FarLayerActive() const;
	/// Whether the outdoor heightmap is ready for far-layer underground rejection.
	bool TerrainHeightmapReady() const;
	/// Creates the interior layer's cache buffers, probe records and face textures.
	void SetupInteriorResources();
	/// Whether the interior layer runs this frame: indoors, enabled, shaders compiled.
	bool InteriorLayerActive() const;
	/// Ages, fills and gathers the interior layer; call after the prep pass and before the cascades.
	void DrawInterior(PassCB& cb);
	bool PrepareFrame(bool ssgiActive, const SkylightingInputs& skylighting);
	void SetupOptionalLayers(const SkylightingInputs& skylighting);
	void DrawFrame(const SkylightingInputs& skylighting);
	void UnbindPass();
	void UnbindDraw();
	void DrawPrepPass(PassCB& cb, const SkylightingInputs& skylighting, ID3D11ShaderResourceView* const* iblSRVs, bool prepSkylighting, const void* albedoWorld);
	void DrawFarPass(PassCB& cb, const SkylightingInputs& skylighting, ID3D11ShaderResourceView* const* iblSRVs, ID3D11ShaderResourceView* terrainHeight);
	int DrawCascadePass(PassCB& cb, const SkylightingInputs& skylighting, ID3D11ShaderResourceView* const* iblSRVs, bool ambientActive);
	bool DrawResolvePackPass(PassCB& cb, int write, bool ambientActive);
	/// Creates the traced-ambient textures on first use.
	void SetupAmbientResources();
	/// Creates the traced AO's textures and loads its occluder table on first use.
	void SetupAOResources();
	/// Whether the traced AO can run: shaders compiled and its occluder table not known to be missing.
	bool TracedAOAvailable() const;
	/// Runs the traced AO at full resolution and leaves its flags in cb; false when the cascade AO has to stand in.
	bool DrawTracedAO(PassCB& cb);

	/// Mirrors CORTAOPrepassParameters, CORTAOMainPassParameters and CORTAOFilterPassParameters, in that order.
	struct alignas(16) AOCB
	{
		uint PrepassPackedResolution;
		float DepthScale;
		float DepthOffset;
		uint PrepassSeed;
		uint MipCount;
		uint _pad0[3];

		uint PackedResolution;
		uint RandomSeed;
		float NormalBias;
		float Radius;
		float UnprojectParams[4];
		float ProjectionParams[4];
		float MaxApparentCircleRadiusCoefficient;
		float MipBias;
		float InverseMaxSlopeCompensation;
		float BackfaceThreshold;
		float BackfaceBoost;
		uint _pad1[3];

		uint FilterPackedResolution;
		float DepthSensitivity;
		float NormalSensitivity;
		uint _pad2;
	};
	static_assert(sizeof(AOCB) == 128, "AOCB must match the three CORTAO parameter structs");
	static constexpr uint kAOMaxMips = 8;

	eastl::unique_ptr<ConstantBuffer> passCB = nullptr;
	eastl::unique_ptr<ConstantBuffer> compositeCB = nullptr;
	eastl::unique_ptr<Texture2D> texDepthNormal[2] = { nullptr, nullptr };  ///< Half res view z and normal; this frame and last.
	eastl::unique_ptr<Texture2D> texDepthSlope = nullptr;                   ///< Half res slope of 1 / view z across the screen.
	static constexpr uint kRadianceMips = 6;
	eastl::unique_ptr<Texture2D> texRadiance = nullptr;  ///< Half res lit radiance with a mip chain.
	winrt::com_ptr<ID3D11UnorderedAccessView> uavRadianceMips[kRadianceMips];
	winrt::com_ptr<ID3D11ShaderResourceView> srvRadianceMips[kRadianceMips];
	eastl::unique_ptr<Texture2D> texCascade[2] = { nullptr, nullptr };        ///< Ping-pong merged cascades.
	eastl::unique_ptr<Texture2D> texCascadeMoment[2] = { nullptr, nullptr };  ///< Ping-pong direction of the merged light, alongside texCascade.
	eastl::unique_ptr<Texture2D> texCascadeShare[2] = { nullptr, nullptr };
	eastl::unique_ptr<Texture2D> texIrradianceAO[2] = { nullptr, nullptr };  ///< Half res near-layer output; this frame and last.
	eastl::unique_ptr<Texture2D> texHistoryStats[2] = { nullptr, nullptr };  ///< Half res frames accumulated and temporal spread; this frame and last.
	eastl::unique_ptr<Texture2D> texMoment[2] = { nullptr, nullptr };        ///< Half res direction of the near-layer light; this frame and last.
	eastl::unique_ptr<Texture2D> texPacked = nullptr;                        ///< Full res irradiance + AO for the deferred composite.
	eastl::unique_ptr<Texture2D> texCascadeEnv[2] = { nullptr, nullptr };    ///< Ping-pong environment light surviving the trace, alongside texCascade.
	eastl::unique_ptr<Texture2D> texAmbient[2] = { nullptr, nullptr };       ///< Half res share of the environment reaching each pixel; this frame and last.
	eastl::unique_ptr<Texture2D> texPackedAmbient = nullptr;                 ///< Full res ambient visibility for the deferred composite.
	eastl::unique_ptr<ConstantBuffer> aoCB = nullptr;
	eastl::unique_ptr<Texture2D> texAOPacked = nullptr;  ///< Full res linear depth with a coarse normal in its low bits, with mips.
	winrt::com_ptr<ID3D11UnorderedAccessView> uavAOPackedMips[kAOMaxMips];
	eastl::unique_ptr<Texture2D> texAORaw = nullptr;                     ///< Full res traced AO before its spatial filter.
	eastl::unique_ptr<Texture2D> texAOFiltered = nullptr;                ///< Full res traced AO before temporal accumulation.
	eastl::unique_ptr<Texture2D> texAO[2] = { nullptr, nullptr };        ///< Full res traced AO (x) and the view depth it was made at (y); this frame and last.
	winrt::com_ptr<ID3D11ShaderResourceView> aoOccluderTable = nullptr;  ///< Rays blocked by an occluder of a given direction and size.
	winrt::com_ptr<ID3D11ComputeShader> aoPrepassCS = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> aoMainCS[kAOQualityCount];
	winrt::com_ptr<ID3D11ComputeShader> aoFilterCS = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> aoTemporalCS = nullptr;
	uint aoMips = 0;
	uint aoHistoryFrame = 0;  ///< Frame the traced AO last ran; its history is usable on the next one only.
	bool aoSetupDone = false;
	bool ambientReady = false;
	bool ambientHasHistory = false;
	bool ambientAllocationFailed = false;
	bool drawFailed = false;
	bool lastTracedAO = false;
	bool lastOptionalFallback = false;
	int current = 0;  ///< Which of the history pairs is written this frame.
	bool hasHistory = false;
	bool packedReady = false;
	bool resourcesReady = false;
	std::atomic_bool queuedHistoryReset{ true };
	bool ssgiActive = false;
	bool skyAvailable = false;
	bool previousInterior = false;
	bool previousFarActive = false;
	bool previousFarZenithActive = false;
	bool previousFarCoverageActive = false;
	bool previousInteriorActive = false;
	bool previousTerrainActive = false;
	bool previousMeasureAlbedo = false;
	bool previousLightsScene = false;
	bool previousReplaceAmbient = false;
	float previousAmbientBounce = 1.0f;
	bool allocationFailed = false;
	uint allocationExtent[2] = {};
	uint previousWorkSize[2] = {};
	uint previousFullSize[2] = {};
	uint previousFrame = 0;
	uint radianceMips = 0;
	winrt::com_ptr<ID3D11SamplerState> pointSampler = nullptr;
	winrt::com_ptr<ID3D11SamplerState> linearSampler = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> prepCS = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> cascadeCS = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> resolveCS = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> packCS = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> downsampleCS = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> farCS = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> albedoSplatCS = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> albedoMapCS = nullptr;
	eastl::unique_ptr<Texture2D> texAlbedoSplat = nullptr;                ///< Per-frame fixed-point albedo sums, five texels per map cell.
	eastl::unique_ptr<Texture2D> texAlbedoMap[2] = { nullptr, nullptr };  ///< Ping-pong top-down albedo per world cell, plus a row for the screen-wide average.
	int albedoMapCurrent = 0;                                             ///< Which albedo map holds this frame's result.
	int albedoOrigin[2] = { 0, 0 };                                       ///< World cell of the map's lowest corner when it was last updated.
	bool albedoMapValid = false;                                          ///< Whether the other map holds last frame's cells; false starts it over.
	const void* albedoOwner = nullptr;                                    ///< Worldspace the albedo map was filled in; a change starts it over.
	eastl::unique_ptr<Texture3D> texFar = nullptr;                        ///< Far layer ambient cubes, six faces stacked along z.
	uint farDims[3] = { 0, 0, 0 };

	// Interior layer; sizes mirror Interior.hlsli.
	static constexpr uint kInteriorCacheLevels = 3;
	static constexpr uint kInteriorCacheSlots = 1u << 15;
	static constexpr uint kInteriorCacheFaces = 6;
	static constexpr uint kInteriorProbeDim = 32;
	static constexpr float kInteriorProbeSpacing = 64.0f;
	eastl::unique_ptr<StructuredBuffer> interiorKeys = nullptr;
	eastl::unique_ptr<StructuredBuffer> interiorAccums = nullptr;
	eastl::unique_ptr<StructuredBuffer> interiorBins = nullptr;
	eastl::unique_ptr<StructuredBuffer> interiorProbes = nullptr;
	eastl::unique_ptr<StructuredBuffer> interiorCycles = nullptr;  ///< per probe: running mean of its current cycle of eight ray rotations
	eastl::unique_ptr<Texture3D> interiorFaces[6];
	eastl::unique_ptr<Texture3D> interiorInfo = nullptr;  ///< per probe: face reaches, validity and offset
	winrt::com_ptr<ID3D11SamplerState> wrapSampler = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> interiorAgeCS = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> interiorInjectCS = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> interiorCoarsenCS[2];  ///< cache levels 1 and 2 rebuilt from the level below
	winrt::com_ptr<ID3D11ComputeShader> interiorProbeCS = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> interiorPublishCS = nullptr;
	const void* interiorOwner = nullptr;  ///< Interior cell (or no-sky worldspace) the caches were filled in; a change resets them.
	bool interiorNeedsReset = true;
	uint outputSize[2] = { 0, 0 };
	uint cascadeTexSize[2] = { 0, 0 };
};
