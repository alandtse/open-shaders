#pragma once

#include <d3d11_1.h>

#include "Buffer.h"
#include "GpuPass.h"
#include "GrassOptimizations/GrassBucketStore.h"
#include "HiZPyramid.h"
#include "Utils/LazyShader.h"
#include "Utils/WorldCamera.h"

/** @brief Renders grass buckets with indirect draws and instance culling. */
struct GrassOptimizations : Feature
{
public:
	virtual inline std::string GetName() override { return "Grass Optimizations"; }
	virtual std::string GetDisplayName() override { return T("feature.grass_optimizations.name", "Grass Optimizations"); }
	virtual inline std::string GetShortName() override { return "GrassOptimizations"; }
	virtual inline std::string_view GetShaderDefineName() override { return "GRASS_OPTIMIZATIONS"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kFoliage; }

	virtual bool SupportsVR() override { return true; }

	/** @brief Returns true only for the Grass shader type. */
	bool HasShaderDefine(RE::BSShader::Type shaderType) override;

	/** @brief Returns a description and list of key features for the UI summary. */
	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.grass_optimizations.description", "Rewrites grass rendering around GPU-driven culling and instancing, consolidating thousands of engine draw calls into a handful of indirect draws and removing hidden grass before it costs anything."),
			{ T("feature.grass_optimizations.key_feature_1", "Consolidates per-shape grass draws into one instanced indirect draw per mesh tier per grass type"),
				T("feature.grass_optimizations.key_feature_2", "GPU compute culling of individual instances by frustum, distance and projected size"),
				T("feature.grass_optimizations.key_feature_3", "Hi-Z occlusion culling skips grass hidden behind objects before the vertex shader runs"),
				T("feature.grass_optimizations.key_feature_4", "Configurable render distance beyond the vanilla INI cap with density scaling"),
				T("feature.grass_optimizations.key_feature_5", "Optional mesh-swap LOD and simplified shading for distant grass") } };
	};

	struct Settings
	{
		bool Enabled = true;
		float FullDetailPixelSize = 10.0f;
		float MinDensity = 0.12f;
		float MeshCostBias = 0.25f;
		float CostBiasStartDistance = 6000.0f;
		float InvisibleFadeCull = 0.0f;
		float RenderDistanceOverride = 0.0f;
		bool EnableEdgeFade = true;
		float EdgeFadeFraction = 0.25f;
		bool EnableOcclusionCulling = true;
		float SimpleShadingPixelSize = 8.0f;
		// Occlusion bias as a fraction of view depth.
		float OcclusionDepthBias = 0.02f;
		float OcclusionTightness = 0.9f;
		bool EnableMeshLOD = true;
		bool EnableMidLOD = true;
		float MidLODPixelSize = 25.0f;
		bool EnableFarLOD = true;
		float FarLODPixelSize = 14.0f;
		float MeshLODBandPixels = 3.0f;
	};

	Settings settings;

	/** @brief Draws the ImGui settings panel for grass optimizations configuration. */
	virtual void DrawSettings() override;
	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;
	virtual void RestoreDefaultSettings() override;

	/** @brief Creates the constant buffers and queries the immediate context for D3D11.1 support. */
	virtual void SetupResources() override;

	/** @brief Releases cached compute shaders so they recompile on next use. */
	virtual void ClearShaderCache() override;
	/** @brief Processes lifecycle events and completed LOD loads at Present. */
	virtual void Reset() override;

	/** @brief Restores the vanilla path before runtime unloading. */
	virtual void OnRuntimeDisabled() override;

	/** @brief Installs the grass capture, culling and draw hooks after all plugins have loaded. */
	virtual void PostPostLoad() override;
	virtual bool WantsGrassMeshHooks() const override { return true; }
	/** @brief Records the loaded source mesh for grass LOD lookup. */
	virtual void OnGrassMeshLoaded(RE::BSMultiStreamInstanceTriShape* a_shape, const RE::GrassParam* a_param, const char* a_modelPath) override;
	/** @brief Schedules removal of a destroyed grass shape's captured instances. */
	virtual void OnGrassMeshDestroyed(RE::BSMultiStreamInstanceTriShape* a_shape) override;

	/** @brief Selects engine setup, bucket setup or a pass covered by bucket draws. */
	enum class GrassPassSetup
	{
		kNative,
		kOptimized,
		kCovered
	};

	/** @brief Sets up the native or optimized path and reports which path owns the pass. */
	GrassPassSetup SetupGrassPass(RE::BSShader* shader, RE::BSRenderPass* pass);

private:
	/** @brief Lazily compiles the culling shader. */
	ID3D11ComputeShader* GetCullCS();

	struct alignas(16) CullParamsCB
	{
		float frustumPlanes[12][4];

		uint32_t eyeCount;
		float padEye[3];

		// Retain the main view when shadow passes replace PerFrame.
		float cameraViewProj[2][4][4];
		float cameraPos[2][4];

		float pad0;
		float fullDetailPixelSize;
		float lodMinKeep;
		float lodFadeBand;

		float meshCostBias;
		float projScale;
		float maxDistSq;
		uint32_t edgeFadeEnabled;

		float alphaParam1;
		float alphaParam2;
		float fadeNow;
		float fadeInTimeRcp;

		float invisibleFadeCull;
		float simpleShadingPixelSize;
		float reverseProjection;
		float midLODPixelSize;

		float meshLODBandPx;
		float hiZEnabled;
		float hiZSizeX;
		float hiZSizeY;

		float projectionWLength[2];
		float hiZMipCount;
		float occlusionDepthBias;
		float costBiasStartDist;

		float farLODPixelSize;
		float edgeFadeFraction;
		float occlusionTightness;
		// NDC depth = ndcDepthAtInfinity + ndcDepthNumerator / w.
		float ndcDepthAtInfinity;
		float ndcDepthNumerator;
		float pad3[2];
	};
	STATIC_ASSERT_ALIGNAS_16(CullParamsCB);
	static_assert(sizeof(CullParamsCB) == 496 && offsetof(CullParamsCB, edgeFadeEnabled) == 396 && offsetof(CullParamsCB, reverseProjection) == 424 &&
				  offsetof(CullParamsCB, projectionWLength) == 448 && offsetof(CullParamsCB, edgeFadeFraction) == 472 && offsetof(CullParamsCB, occlusionTightness) == 476 &&
				  offsetof(CullParamsCB, ndcDepthAtInfinity) == 480 && offsetof(CullParamsCB, ndcDepthNumerator) == 484);

	struct alignas(16) CullBucketCB
	{
		uint32_t groupCount;
		uint32_t sliceTableOffset;
		uint32_t sliceCount;
		uint32_t groupBase;  // Records hold group indices relative to this bucket's range in the group pool.

		uint32_t tierStride;
		uint32_t outputOffset;
		uint32_t argsOffset;
		float occlusionRadius;

		float boundExtent;
		float modelRadius;
		float distScale;
		float minPixelScale;

		float midLODEnabled;
		float farLODEnabled;
		float complexThreshold;
		float midLODMeshCost;

		float wavePeriod;
		float timeBase;
		float prevTimeBase;
		float farLODMeshCost;

		std::array<float, kTierCount> canopyHeights;
		// Lowest alpha threshold among the bucket's depth-writing draws.
		float alphaTestRef;
	};
	STATIC_ASSERT_ALIGNAS_16(CullBucketCB);
	// Draw metadata offsets must match GrassBucket in RunGrass.hlsl.
	static_assert(sizeof(CullBucketCB) == 96 && offsetof(CullBucketCB, groupCount) == 0 && offsetof(CullBucketCB, groupBase) == 12 && offsetof(CullBucketCB, complexThreshold) == 56 &&
				  offsetof(CullBucketCB, outputOffset) == 20 && offsetof(CullBucketCB, argsOffset) == 24 && offsetof(CullBucketCB, occlusionRadius) == 28 &&
				  offsetof(CullBucketCB, midLODMeshCost) == 60 && offsetof(CullBucketCB, farLODMeshCost) == 76 &&
				  offsetof(CullBucketCB, canopyHeights) == 80 && offsetof(CullBucketCB, alphaTestRef) == 92);

	/** @brief A bucket's vertex constants, matching GrassBucket in RunGrass.hlsl. */
	struct alignas(16) DrawBucketCB
	{
		CullBucketCB cull;
		// Reciprocal sway cap height per LOD tier, or 0 for no cap.
		std::array<float, kTierCount> swayRcpHeights;
		uint32_t outputReversed;
	};
	STATIC_ASSERT_ALIGNAS_16(DrawBucketCB);
	static_assert(sizeof(DrawBucketCB) == 112 && offsetof(DrawBucketCB, swayRcpHeights) == 96 && offsetof(DrawBucketCB, outputReversed) == 108);

	/** @brief One bucket's inputs to the cull dispatch, matching CullBucket in GrassCullingCS. */
	struct alignas(16) CullBucketEntry
	{
		CullBucketCB cull;
		// Storm wave time now and last frame, from Wind.
		float stormTimer = 0.0f;
		float stormPrevTimer = 0.0f;
		uint32_t dispatchStart = 0;
		uint32_t windStill = 0;
		uint32_t outputCount = 0;
		uint32_t pad[3]{};
	};
	static_assert(sizeof(CullBucketEntry) == 128 && offsetof(CullBucketEntry, stormTimer) == 96 && offsetof(CullBucketEntry, dispatchStart) == 104 &&
				  offsetof(CullBucketEntry, outputCount) == 112);

	/** @brief Sizes the cull dispatch over every CullBucketEntry, matching DispatchParams in GrassCullingCS. */
	struct alignas(16) CullDispatchCB
	{
		uint32_t bucketCount;
		uint32_t groupCount;
		uint32_t dispatchWidth;
		uint32_t pad;
	};
	STATIC_ASSERT_ALIGNAS_16(CullDispatchCB);

	struct alignas(16) EyeIndexCB
	{
		uint32_t eyeIndex;
		uint32_t eyeSlotBase;
		float pad[2];
	};
	STATIC_ASSERT_ALIGNAS_16(EyeIndexCB);
	static constexpr uint32_t kEyeConstantSlot = 9;
	static constexpr uint32_t kBucketConstantSlot = 10;
	static_assert(kBucketConstantSlot == kEyeConstantSlot + 1);
	static constexpr uint32_t kEyeSlotBytes = 256;

	// Match the c16-c21 fields read by GRASS_OPTIMIZATIONS in RunGrass.hlsl.
	struct alignas(16) GrassPerGeometry
	{
		float fogNearColor[4];
		float windVector[4];
		float dirLightDirection[4];
		float dirLightColor[4];
		float ambientColor[4];
		float scaleMask[4];
	};
	STATIC_ASSERT_ALIGNAS_16(GrassPerGeometry);

	// The b2 window begins at material, placing geometry at the shader's c16.
	struct CullBucketSlot
	{
		DrawBucketCB draw;
		std::array<std::byte, 256 - sizeof(DrawBucketCB)> drawPadding;
		TruePBR::GrassPBRConstants material;
		std::array<std::byte, 256 - sizeof(TruePBR::GrassPBRConstants)> materialPadding;
		GrassPerGeometry geometry;
		std::array<std::byte, 256 - sizeof(GrassPerGeometry)> geometryPadding;
		GrassPerGeometry geometryVR;
		std::array<std::byte, 256 - sizeof(GrassPerGeometry)> geometryVRPadding;
		DrawBucketCB simple;
		std::array<std::byte, 256 - sizeof(DrawBucketCB)> simplePadding;
	};

	/** @brief Stores six frustum planes in padded batches of four. */
	struct FrustumSoA
	{
		__m128 nx[2], ny[2], nz[2], d[2];
		struct Plane
		{
			__m128 nx, ny, nz, d;
		};
		Plane planes[6];  // Broadcast each coefficient to test four runs at once.
	};

	/** @brief Four axis-aligned boxes in structure-of-arrays form, one per SSE lane. */
	struct BoxBatch
	{
		__m128 lx, ly, lz, hx, hy, hz;

		BoxBatch(const GrassBucket::SliceRunBatch& batch, __m128 padding) :
			lx(_mm_sub_ps(_mm_load_ps(batch.loX), padding)), ly(_mm_sub_ps(_mm_load_ps(batch.loY), padding)), lz(_mm_sub_ps(_mm_load_ps(batch.loZ), padding)),
			hx(_mm_add_ps(_mm_load_ps(batch.hiX), padding)), hy(_mm_add_ps(_mm_load_ps(batch.hiY), padding)), hz(_mm_add_ps(_mm_load_ps(batch.hiZ), padding))
		{}

		/** @brief Squared distance from the camera to each box's nearest point. */
		__m128 NearestDistanceSq(__m128 camX, __m128 camY, __m128 camZ) const
		{
			const __m128 zero = _mm_setzero_ps();
			const __m128 dx = _mm_max_ps(_mm_max_ps(_mm_sub_ps(lx, camX), _mm_sub_ps(camX, hx)), zero);
			const __m128 dy = _mm_max_ps(_mm_max_ps(_mm_sub_ps(ly, camY), _mm_sub_ps(camY, hy)), zero);
			const __m128 dz = _mm_max_ps(_mm_max_ps(_mm_sub_ps(lz, camZ), _mm_sub_ps(camZ, hz)), zero);
			return _mm_add_ps(_mm_add_ps(_mm_mul_ps(dx, dx), _mm_mul_ps(dy, dy)), _mm_mul_ps(dz, dz));
		}

		/** @brief Squared distance from the camera to each box's farthest corner. */
		__m128 FarthestDistanceSq(__m128 camX, __m128 camY, __m128 camZ) const
		{
			const __m128 sign = _mm_set1_ps(-0.0f);
			const __m128 fx = _mm_max_ps(_mm_andnot_ps(sign, _mm_sub_ps(lx, camX)), _mm_andnot_ps(sign, _mm_sub_ps(hx, camX)));
			const __m128 fy = _mm_max_ps(_mm_andnot_ps(sign, _mm_sub_ps(ly, camY)), _mm_andnot_ps(sign, _mm_sub_ps(hy, camY)));
			const __m128 fz = _mm_max_ps(_mm_andnot_ps(sign, _mm_sub_ps(lz, camZ)), _mm_andnot_ps(sign, _mm_sub_ps(hz, camZ)));
			return _mm_add_ps(_mm_add_ps(_mm_mul_ps(fx, fx), _mm_mul_ps(fy, fy)), _mm_mul_ps(fz, fz));
		}

		/** @brief Returns each box's maximum plane distance. Negative values reject the box. */
		__m128 MaxPlaneDistance(const GrassOptimizations::FrustumSoA::Plane& plane) const
		{
			// blendv keys off the normal's sign bit.
			return PlaneDistance(plane, _mm_blendv_ps(hx, lx, plane.nx), _mm_blendv_ps(hy, ly, plane.ny), _mm_blendv_ps(hz, lz, plane.nz));
		}

		/** @brief Returns each box's minimum plane distance. Nonnegative values mean the box is inside. */
		__m128 MinPlaneDistance(const GrassOptimizations::FrustumSoA::Plane& plane) const
		{
			return PlaneDistance(plane, _mm_blendv_ps(lx, hx, plane.nx), _mm_blendv_ps(ly, hy, plane.ny), _mm_blendv_ps(lz, hz, plane.nz));
		}

	private:
		static __m128 PlaneDistance(const GrassOptimizations::FrustumSoA::Plane& plane, __m128 x, __m128 y, __m128 z)
		{
			const __m128 dot = _mm_add_ps(_mm_add_ps(_mm_mul_ps(plane.nx, x), _mm_mul_ps(plane.ny, y)), _mm_mul_ps(plane.nz, z));
			return _mm_sub_ps(dot, plane.d);
		}
	};

	/** @brief Returns the occupied SSE lanes for up to four remaining boxes. */
	static uint32_t LaneMask(uint32_t remaining);
	/** @brief Splits a dispatch into rows within the per-dimension group limit. */
	static uint32_t DispatchWidth(uint32_t groupCount);

	/** @brief Transposes the frustum once per frame. Inactive planes become always-pass slots. */
	static void BuildFrustumSoA(FrustumSoA& out, const RE::NiFrustumPlanes& f);

	/** @brief Test a coarse AABB and return the planes its children still need to test. */
	static bool ClassifyAabb(const FrustumSoA& f, __m128 lo, __m128 hi, uint32_t& intersectingPlanes);

	/** @brief The main camera's per-eye positions and view-projections, taken from one source so CPU and GPU culling agree. */
	using CullView = Util::WorldCameraData;

	/** @brief Uploads admitted data and culls grass once per frame using the validated main camera. */
	void UpdateGrass(const RE::NiCamera* cam, const CullView& view);

	/** @brief Applies the enabled setting at a render-thread frame boundary. */
	void ApplyActive(bool a_active);
	void QueueEnabledSync();

	/** @brief Builds visibility and dispatches culling for the validated main camera. */
	void CullGrass(const RE::NiCamera* cam, const CullView& view);

	/** @brief Returns the exterior directional light used by optimized grass constants. */
	static RE::NiDirectionalLight* GetSunLight();

	bool HasCurrentCull() const;

	/** @brief Requires ResetCullState() before appending visible runs to the slice table. */
	void CullBucketSlices(GrassBucket& b, const FrustumSoA& frustumSoA, __m128 camPosV);

	/** @brief Unions visible groups from both eyes without duplicating source ranges. */
	void CullBucketStereoSlices(GrassBucket& bucket, const FrustumSoA* frustums, uint32_t eyeCount, __m128 cameraPosition);

	/** @brief Returns true only when every visible group fails frustum culling in every eye. */
	bool IsBucketEmpty(const GrassBucket& bucket, const CullParamsCB& params, const RE::NiFrustumPlanes* frustums) const;

	/** @brief Returns the conservative squared distance limit for a bucket. */
	float BucketMaxDistanceSq(const GrassBucket& b) const;

	/** @brief Tests cached blocks, then culls runs in partially visible blocks. */
	void CullBucketSliceBlocks(GrassBucket& b, const FrustumSoA& frustumSoA, __m128 camPosV, uint32_t planeMask, bool allWithinDistance, float maxDistanceSq);

	/** @brief Tests runs [firstRun, endRun) in batches of four. */
	void CullSliceRuns(GrassBucket& b, const FrustumSoA& frustumSoA, __m128 camPosV, uint32_t firstRun, uint32_t endRun, uint32_t planeMask, bool withinDistance, float maxDistanceSq);

	/** @brief Appends visible groups, coalescing adjacent ranges. */
	void AppendVisibleGroups(GrassBucket& b, uint32_t firstGroup, uint32_t groupCount);

	/** @brief Clips visible ranges to resident groups below `groupLimit`. */
	void ClipVisibleGroups(GrassBucket& b, uint32_t groupLimit);

	/** @brief Drops this frame's cull results, so no bucket draws until the next cull. */
	void DisableOptimizedDraws();

	/** @brief Returns whether the feature currently owns grass rendering. */
	bool OwnsGrass() const { return loaded && active && ownsGrass.load(std::memory_order_acquire); }

	const GrassBucketStore::CullSnapshot* ActiveSnapshot() const { return OwnsGrass() ? bucketStore.GetCullSnapshot() : nullptr; }

	/** @brief Returns whether PerFrame contains the main camera rather than a reflection, cubemap or shadow camera. */
	static bool IsMainCameraPerFrame(const RE::NiPoint3& eyePosition);

	/** @brief Uploads resources, builds Hi-Z, and dispatches grass culling. */
	void UploadCullState(ID3D11DeviceContext* ctx, CullParamsCB& params);

	/** @brief Fills every visible bucket's slot of the per-bucket constant buffer with one map. */
	bool UploadCullBucketConstants(ID3D11DeviceContext* ctx);

	/** @brief Uploads this frame's visible slice ranges, growing the table when needed. */
	bool UploadSliceTable(ID3D11DeviceContext* ctx);

	/** @brief Culls every visible bucket from the shared pools in one dispatch. Returns false if its inputs cannot be created. */
	bool DispatchCull(ID3D11DeviceContext* ctx);

	/** @brief Grows the slotted per-bucket constant buffer to hold at least `slots` entries. */
	bool EnsureCullBucketCapacity(uint32_t slots);

	bool IsBucketDrawable(const GrassBucket& b) const { return HasCurrentCull() && b.sliceTableCount; }

	/** @brief Binds the geometry and material constants for a ready optimized bucket. */
	void SetupOptimizedPass(const GrassBucket& b, bool isDepthPass);

	/** @brief Binds the bucket's specialized pixel shader in color passes. Returns true if it is the simple shader. */
	bool BindSpecializedPS(const GrassBucket& b, bool isSimplePass);

	/** @brief Constant buffers an optimized pass replaces, held until the draw restores them. */
	struct EngineConstantBindings
	{
		ID3D11Buffer* buffers[3]{};  // VS b2, PS b1, PS b2
		UINT first[3]{};
		UINT count[3]{};
		bool valid = false;
	};
	EngineConstantBindings engineBindings;

	/** @brief Remembers the engine's per-geometry constant buffers before the first optimized setup overwrites them. */
	void CaptureEngineBindings();

	/** @brief Hands the remembered engine buffers to the draw's save slots, replacing the bucket window it would otherwise restore. */
	void TakeEngineBindings(ID3D11Buffer* (&a_saved)[5], UINT (&a_first)[5], UINT (&a_count)[5]);

	/** @brief Issue a bucket's indirect draws, one per eye, for one active draw group. @param simplePS The bound pixel shader samples no PBR maps except emissive. */
	void DrawBucketDrawGroup(GrassBucket& b, uint32_t drawGroup, uint32_t tier, bool simplePS = false);

	/** @brief Issue a bucket's indirect draws for each active tier. */
	void DrawBucket(GrassBucket& b, bool isSimplePass);

	/** @brief Rebinds the technique's pixel shader and invalidates cached draw state. */
	void RestoreBasePassPS();

	/** @brief Ends profiling and invalidates cached draw state. */
	void EndDrawPass();

	// Profile a technique's draws together to stay within the timer budget.
	std::optional<ScopedGpuPass> drawPass;
	// Native draws invalidate this technique's cached engine state.
	bool leanCommitReady = false;
	float committedAlphaTestRef = 0.0f;
	ID3D11PixelShader* basePassPS = nullptr;
	ID3D11PixelShader* boundOverridePS = nullptr;
	uint32_t activeDrawGroupMask = 0;

	GrassBucketStore bucketStore;

	uint32_t lastFrame = UINT32_MAX;
	// Last frame PerFrame matched the main camera.
	uint32_t mainCameraFrame = 0;

	std::atomic<bool> active{ false };
	bool transitionQueued = false;
	std::unique_ptr<ConstantBuffer> eyeIndexCB;

	std::unique_ptr<Buffer> cullBucketBuffer;
	uint32_t cullBucketBufferCapacity = 0;
	std::unique_ptr<ConstantBuffer> cullDispatchCB;
	// Cull inputs follow visibleBuckets and constant-buffer slot order.
	std::vector<CullBucketEntry> cullEntries;

	winrt::com_ptr<ID3D11DeviceContext1> ctx1;

	Util::LazyShader<ID3D11ComputeShader> cullCS;
	// Startup capability decision for replacing engine grass draws.
	std::atomic<bool> ownsGrass{ false };
	// A failed cull returns grass to the engine at Present, so one frame never mixes both renderers.
	bool releaseGrassAtPresent = false;

	std::unique_ptr<ConstantBuffer> cullParamsCB;
	// FeatureData has no skylighting data yet when culling runs.
	std::unique_ptr<ConstantBuffer> cullSkylightingCB;

	std::unique_ptr<ConstantBuffer> cullBucketCB;
	uint32_t cullBucketCBSlots = 0;
	inline static constexpr uint32_t kSlotBytes = sizeof(CullBucketSlot);
	inline static constexpr uint32_t kSlotMaterialOffset = offsetof(CullBucketSlot, material);
	inline static constexpr uint32_t kSlotSimpleOffset = offsetof(CullBucketSlot, simple);
	static_assert(sizeof(CullBucketSlot) == 1280 && offsetof(CullBucketSlot, draw) == 0 &&
				  kSlotMaterialOffset == 256 && offsetof(CullBucketSlot, geometry) == 512 && offsetof(CullBucketSlot, geometryVR) == 768 && kSlotSimpleOffset == 1024);

	std::unique_ptr<ConstantBuffer> vanillaDrawCB;

	// Shared visible-run ranges indexed by each bucket's table window.
	std::unique_ptr<Buffer> sliceTable;
	uint32_t sliceTableCapacity = 0;
	std::vector<std::pair<uint32_t, uint32_t>> sliceTableCPU;
	// Ordered by cull slot.
	std::vector<GrassBucket*> visibleBuckets;
	// Rebuilding runs reuploads all bucket groups, so allow one rebuild per frame.
	uint32_t rebuildBudget = 0;
	std::vector<uint32_t> cullArguments;

	float timeAccum = 0.0f;
	float fadeInTimeRcp = 0.0f;
	float timeBase = 0.0f;
	float prevTimeBase = 0.0f;
	float grassStartFadeDistance = 0.0f;
	float vanillaMaxDistance = 0.0f;
	float maxGrassDistance = 0.0f;
	float maxDistSq = 0.0f;

	struct Hooks
	{
		static void DrawVanilla(RE::BSMultiStreamInstanceTriShape* geometry);

		// All grass shapes share one parent, so intercept its culling traversal.
		struct NiNode_OnVisible
		{
			static void thunk(RE::NiNode* This, RE::NiCullingProcess* process, std::int32_t alphaGroupIndex);
			inline static REL::Relocation<decltype(thunk)> func;
			inline static std::atomic<RE::NiNode*> grassRoot{ nullptr };
			inline static std::atomic<uint32_t> mainViewVisitFrame{ 0 };
		};

		// Shapes span 12x12 cells, so a cell unload removes groups rather than shapes.
		struct RemoveGroup
		{
			static void thunk(RE::BSMultiStreamInstanceTriShape* shape, std::uint32_t index);
			inline static REL::Relocation<decltype(thunk)> func;
		};

		struct AddGroup
		{
			static std::uint32_t thunk(RE::BSMultiStreamInstanceTriShape* shape, std::uint32_t count, std::uint16_t* instanceData, std::uint32_t instanceShorts, float boundPadding);
			inline static REL::Relocation<decltype(thunk)> func;
		};

		struct DoneAddingInstances
		{
			static void thunk(RE::BSMultiStreamInstanceTriShape* shape, RE::BSTArray<std::uint32_t>& groupIndices);
			inline static REL::Relocation<decltype(thunk)> func;
		};

		struct BSGrassShader_SetupGeometry
		{
			static void thunk(RE::BSShader* This, RE::BSRenderPass* a2, std::uint32_t flags);
			inline static REL::Relocation<decltype(thunk)> func;
		};

		struct BSGrassShader_SetupMaterial
		{
			static void thunk(RE::BSShader* This, const RE::BSLightingShaderMaterialBase* material);
			inline static REL::Relocation<decltype(thunk)> func;
		};

		struct BSGrassShader_RestoreTechnique
		{
			static void thunk(RE::BSShader* This, std::uint32_t technique);
			inline static REL::Relocation<decltype(thunk)> func;
		};

		struct AddGroupGIDBuffer
		{
			static std::uint32_t thunk(RE::BSMultiStreamInstanceTriShape* a1, RE::BSMultiStreamInstanceTriShape::GroupHeader* a2, std::uint16_t* a3);
			inline static REL::Relocation<decltype(thunk)> func;
		};

		struct AddQueuedGroupGIDBuffer
		{
			static void thunk(RE::BSMultiStreamInstanceTriShape* shape, RE::BSMultiStreamInstanceTriShape::GroupHeader* header, std::uint16_t* instanceData, RE::BSTArray<std::uint32_t>& groupIndices);
			inline static REL::Relocation<decltype(thunk)> func;
		};

		struct AddQueuedGroupGIDFile
		{
			static void thunk(RE::BSMultiStreamInstanceTriShape* shape, RE::BSStream* stream, RE::BSTArray<std::uint32_t>& groupIndices);
			inline static REL::Relocation<decltype(thunk)> func;
		};

		struct AttachQueuedGroups
		{
			static void thunk();
			inline static REL::Relocation<decltype(thunk)> func;
			inline static std::atomic<bool> pendingCapture{ false };
		};

		struct AddGroupGIDFile
		{
			static void thunk(RE::BSMultiStreamInstanceTriShape* a1, RE::BSStream* a2);
			inline static REL::Relocation<decltype(thunk)> func;
		};

		struct DrawInstanceTriShape
		{
			static void thunk(RE::BSRenderPass* curPass, RE::BSMultiStreamInstanceTriShape* geometry);
			inline static REL::Relocation<decltype(thunk)> func;
		};

		/** @brief An engine code span whose vanilla and optimized bytes can be swapped at runtime. */
		struct CodePatch
		{
			std::uintptr_t address = 0;
			std::size_t size = 0;
			std::array<std::uint8_t, 16> vanillaBytes{};
			std::array<std::uint8_t, 16> optimizedBytes{};

			void CaptureVanilla(std::uintptr_t a_address, std::size_t a_size)
			{
				address = a_address;
				size = a_size;
				std::memcpy(vanillaBytes.data(), reinterpret_cast<const void*>(address), size);
			}

			void CaptureOptimized() { std::memcpy(optimizedBytes.data(), reinterpret_cast<const void*>(address), size); }
		};

		static CodePatch drawLoopPatch;
		static CodePatch fadeBufferPatch;

		/** @brief Swaps the grass draw-loop and fade-buffer engine patches between optimized and vanilla code. Writes nothing and returns false if either site holds unexpected bytes. */
		static bool SetEnginePatches(bool a_optimized)
		{
			const std::array patches{ &drawLoopPatch, &fadeBufferPatch };
			for (auto* patch : patches) {
				const auto* expected = a_optimized ? patch->vanillaBytes.data() : patch->optimizedBytes.data();
				if (!REL::verify_code(patch->address, expected, patch->size)) {
					logger::error("[GRASS OPTIMIZATIONS] engine code at {:X} was modified externally; toggle rejected", patch->address);
					return false;
				}
			}
			for (auto* patch : patches)
				REL::safe_write(patch->address, a_optimized ? patch->optimizedBytes.data() : patch->vanillaBytes.data(), patch->size);
			return true;
		}

		// Optimized draws upload their own buffers, so captured groups need only a CPU copy.
		struct CreateVertexBuffer
		{
			static RE::BSGraphics::VertexBuffer* thunk(void* manager, std::uint32_t byteWidth, void* data, std::uint64_t vertexDesc);
			inline static REL::Relocation<decltype(thunk)> func;
		};

		/** @brief Keeps grass group buffers on the CPU while optimized drawing is active. */
		class CPUBufferScope
		{
		public:
			CPUBufferScope();
			~CPUBufferScope() { active = previous; }
			CPUBufferScope(const CPUBufferScope&) = delete;
			CPUBufferScope& operator=(const CPUBufferScope&) = delete;

			inline static thread_local bool active = false;

		private:
			bool previous;
		};

		/** @brief Applies CPU buffer allocation only during the engine group add. */
		template <class F>
		static decltype(auto) WithOwnedGroups(F&& add)
		{
			CPUBufferScope scope;
			return add();
		}

		static void Install();
	};
};
