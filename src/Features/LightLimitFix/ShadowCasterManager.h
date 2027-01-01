// ShadowCasterManager.h
// Shadow caster scheduling subsystem for LightLimitFix CPU-side shadow allocation.

#pragma once

#include <array>
#include <d3d11.h>
#include <functional>
#include <optional>

#include "RE/B/BSShadowLight.h"
#include "RE/S/ShadowSceneNode.h"

#include "Features/LightLimitFix/ShadowCasterMath.h"
#include "Utils/RestartSettings.h"

struct ImVec4;

namespace ShadowCasterManager
{
	/// Checks intrinsic BSShadowLight type, bypassing IsShadowLight vtable overrides.
	inline bool IsShadowLightType(RE::BSLight* bsLight)
	{
		return skyrim_cast<RE::BSShadowLight*>(bsLight) != nullptr;
	}

	/// A zero here drops the light below the cluster builder's filter
	/// (color*fade > 1e-4); restore only when fully zeroed, not mid-fade.
	inline void RestoreZeroedLodDimmer(RE::BSShadowLight* light)
	{
		if (light && light->lodDimmer == 0.0f)
			light->lodDimmer = 1.0f;
	}

	/// Independent of LightLimitFix::MAX_SHADOW_DEMAND_SLOTS (headers can't
	/// see each other's constant); cross-checked via static_assert in LightLimitFix.cpp.
	inline constexpr uint32_t kMaxShadowDemandSlots = 128;

	/// One frame's published GPU screen-visibility measurement.
	struct ShadowDemandSample
	{
		/// Asymmetric EMA of the per-slot summed demand.
		std::array<float, kMaxShadowDemandSlots> ema{};
		/// Raw last-drained per-slot tile maximum (accumulator units,
		/// 1024==1.0 demand); unfiltered -- only filter is the consumer's sample streak.
		std::array<uint32_t, kMaxShadowDemandSlots> maxLatest{};
		/// Per-slot demand weighted by the light's own shadow test, summed over the taps (lit area x brightness).
		std::array<uint32_t, kMaxShadowDemandSlots> litSum{};
		/// Per-slot OR of LightLimitFixLitCap::Reason bits.
		std::array<uint32_t, kMaxShadowDemandSlots> litReason{};
		/// Best lit tap per slot and its tile id; recorded only while Shadow Demand Instrumentation is on.
		std::array<uint32_t, kMaxShadowDemandSlots> litLatest{};
		std::array<uint32_t, kMaxShadowDemandSlots> litTile{};
		/// False until a reading has landed; every slot must read as fully visible
		/// until then, since "never measured" is not "measured absent".
		bool initialized = false;
		/// A cluster hit its per-cluster light cap this sample, so a visible
		/// light may read as absent everywhere; such a sample advances no streak.
		bool clusterSaturated = false;
		/// Devbench-only, default off: stops redraw admission once `pending`'s
		/// DIRTY partition is exhausted, instead of spending the full budget.
		bool redrawDueGate = false;
		/// Debug instrumentation is live (jittered taps, audit counters enabled).
		bool instrumentation = false;
		/// Increments once per drained frame; distinguishes a fresh sample from a
		/// re-read of the same one behind a stalled readback.
		uint32_t sampleSerial = 0;
		uint64_t lastDrainFrame = 0;
		uint64_t frameCounter = 0;
		/// Demand tiles this frame (ClusterSize.x * ClusterSize.y), the divisor
		/// that turns a projected screen-area fraction into a tap-pitch comparison.
		uint32_t tileCount = 0;
	};

	/// Conservative upper bound on shadowLightsAccum iteration index based on active scheduler settings.
	std::uint32_t MaxShadowAccumIterationBound();

	/// kSHADOWMAPS texture-array slot count allocated by the engine.
	std::uint32_t GetInstalledSlotCount();

	/// True while an engine shadow-scene teardown (ClearLightArrays) is pending.
	bool IsSessionResetPending();

	/// Live VRAM telemetry used for shadow-array sizing decisions and stats.
	struct VRAMInfo
	{
		std::uint64_t currentUsageBytes = 0;  ///< VRAM currently allocated to this process (local heap)
		std::uint64_t budgetBytes = 0;        ///< Driver-suggested budget for this process
		std::uint64_t shadowArrayBytes = 0;   ///< Bytes currently used by the kSHADOWMAPS texture array
		std::uint32_t shadowWidth = 0;        ///< Per-slice width
		std::uint32_t shadowHeight = 0;       ///< Per-slice height
		std::uint32_t shadowSlices = 0;       ///< Current kSHADOWMAPS ArraySize
		std::uint32_t bytesPerSlice = 0;      ///< Per-slice byte cost (width*height*format size)
		bool valid = false;
	};
	VRAMInfo GetVRAMInfo();

	/// Predicts the kSHADOWMAPS texture-array byte size for a given slice count.
	std::uint64_t ProjectShadowArrayBytes(std::uint32_t sliceCount);

	template <typename Fn>
	inline void ForEachShadowLight(const RE::BSTArray<RE::BSShadowLight*>& accum, Fn&& fn)
	{
		const std::uint32_t maxIdx = MaxShadowAccumIterationBound();
		std::uint32_t idx = 0;
		while (idx < maxIdx) {
			RE::BSShadowLight* light = accum[idx];
			const auto raw = reinterpret_cast<std::uintptr_t>(light);
			if (!IsPlausibleShadowLightPtr(raw))
				break;
			fn(light);
			const std::uint32_t step = light->shadowMapCount;
			if (step == 0)
				break;
			const std::uint64_t next = static_cast<std::uint64_t>(idx) + step;
			if (next >= maxIdx)
				break;
			idx = static_cast<std::uint32_t>(next);
		}
	}

	// -------------------------------------------------------------------------
	// Formula parameter indices
	// -------------------------------------------------------------------------
	enum FormulaParams
	{
		kFormulaParam_LightIndex,
		kFormulaParam_LightIntensity,
		kFormulaParam_LightDistance,
		kFormulaParam_LightRadius,
		kFormulaParam_LightX,
		kFormulaParam_LightY,
		kFormulaParam_LightZ,
		kFormulaParam_LightR,
		kFormulaParam_LightG,
		kFormulaParam_LightB,
		kFormulaParam_LightAmbientR,
		kFormulaParam_LightAmbientG,
		kFormulaParam_LightAmbientB,
		kFormulaParam_LightChosenLastFrame,
		kFormulaParam_LightFramesSinceRender,  ///< Frames since slot was last rendered
		kFormulaParam_LightNeverFades,
		kFormulaParam_LightPortalStrict,
		kFormulaParam_LightNS,
		kFormulaParam_LightConverted,
		kFormulaParam_LightDisplacement,    ///< Distance moved since last shadow map render (game units)
		kFormulaParam_PlayerLightDistance,  ///< Distance from player character to light (game units)
		kFormulaParam_LightIsSpot,          ///< 1 if spot light, 0 otherwise
		kFormulaParam_LightSpotVisible,     ///< 1 if spot cone is visible to camera, 1 for non-spots
		kFormulaParam_LightPlayerAttached,  ///< 1 if light is attached to player scene graph
		kFormulaParam_LightCoverage,        ///< Projected solid-angle proxy
		kFormulaParam_LightScreenArea,      ///< Viewport-clamped projected sphere area [0,1]
		kFormulaParam_LightLum,             ///< Rec.709 luminance of diffuse x rendered fade
		kFormulaParam_LightAttCam,          ///< Skyrim falloff attenuation at camera
		kFormulaParam_LightAttPlayer,       ///< Skyrim falloff attenuation at player
		kFormulaParam_LightDynamicCasters,  ///< Dynamic-caster presence: skinned geomList count + player-radius
											///< proxy, or 1 from the split cache's last-accumulate latch

		kFormulaParam_CameraX,
		kFormulaParam_CameraY,
		kFormulaParam_CameraZ,
		kFormulaParam_IsInterior,
		kFormulaParam_TimeOfDay,

		kFormulaParam_FrameTime,     ///< EMA-smoothed frame time (ms)
		kFormulaParam_FrameTarget,   ///< 90th-percentile frame time (ms) target budget ceiling
		kFormulaParam_StableFrames,  ///< Consecutive frames EMA has been below FrameTarget

		kFormulaParam_Max
	};

	// -------------------------------------------------------------------------
	// Expression-based formula evaluator (wraps exprtk)
	// -------------------------------------------------------------------------
	struct FormulaHelper
	{
		FormulaHelper();
		~FormulaHelper();

		FormulaHelper(const FormulaHelper&) = delete;
		FormulaHelper& operator=(const FormulaHelper&) = delete;
		FormulaHelper(FormulaHelper&&) = delete;
		FormulaHelper& operator=(FormulaHelper&&) = delete;

		bool Parse(const std::string& input);
		double Calculate();

		/// Re-parses with a new expression, replacing previous compiled formula.
		bool Reparse(const std::string& input);

		/// Validates `input` string expression compilation without altering active formula.
		static bool Validate(const std::string& input, std::string& errorOut);

		static void SetParam(int32_t index, double value);
		static double GetParam(int32_t index);

	private:
		void* _ptr;
	};

	// -------------------------------------------------------------------------
	// Budget mode enum
	// -------------------------------------------------------------------------
	enum class BudgetModeEnum : int32_t
	{
		Auto = 0,     ///< Deprecated: legacy save-file compatibility (migrated to Formula on load)
		Manual = 1,   ///< Fixed manual slider value
		Formula = 2,  ///< User-editable exprtk expression
	};

	// -------------------------------------------------------------------------
	// Settings
	// -------------------------------------------------------------------------
	/// How a flickering light's cached static shadow follows the light's live origin.
	enum class FlickerShadowModeEnum : int32_t
	{
		Live,    ///< Rebake when the light drifts past the tolerance
		Pinned,  ///< Draw the shadow from the light's rest position
		Warped   ///< Reproject the cached depth to the live origin on the GPU
	};

	struct Settings
	{
		/// Enables shadow caster scheduler (requires restart).
		bool Enabled = true;

		/// Number of simultaneous shadow-casting point/spot lights.
		int32_t ShadowLightCount = 16;

		/// Number of additional converted-light slots when ConvertExcessToNormal is enabled.
		int32_t ConvertedShadowSlots = 32;

		/// Allows newly-chosen lights to draw even if unchosen last frame.
		bool AllowDrawNewLight = true;

		/// Maximum shadow map re-renders permitted per frame.
		int32_t MaxRedrawPerFrame = 16;

		/// Lower bound for MaxRedrawPerFrame to avoid shadow flicker across TAA frames.
		static constexpr int32_t kMinMaxRedrawPerFrame = 4;

		/// Mode determining the per-frame shadow redraw budget allocation.
		BudgetModeEnum BudgetMode = BudgetModeEnum::Manual;

		/// Per-frame time budget for shadow re-renders in milliseconds (Manual mode).
		float RedrawBudgetMs = 7.0f;

		/// Demotes shadow lights exceeding caster limit to normal non-shadow lights.
		bool ConvertExcessToNormal = true;

		/// Promotes normal lights to shadow casters when budget permits.
		bool PromoteNormalToShadow = false;

		/// Matches shadow cull distance to light LOD fade-out distance each frame.
		bool MatchShadowToLightFade = true;

		/// Stores point/spot shadows in a variable-tile atlas texture instead of full slices.
		bool ShadowAtlas = true;

		/// Atlas texture dimension in texels (square).
		std::uint32_t AtlasResolution = 8192;

		/// Force-enables portal-strict on omni, hemisphere, and spot shadow casters.
		bool ForceEnablePortalStrictOmni = true;
		bool ForceEnablePortalStrictHemi = true;
		bool ForceEnablePortalStrictSpot = false;

		// --- Formula strings (exprtk expressions) ---

		/// Light priority scoring exprtk formula.
		std::string ScoreFormula = "max(lightscreenarea, 0.3 * max(lightattcam, lightattplayer)) * (0.5 + 0.5 * min(lightlum, 2) / 2) * (1 + max(0, 1 - lightframessincerender / 8) * 0.2)";

		/// Redraw interval exprtk formula per light.
		std::string RedrawIntervalFormula = "min(10, (max(0, min(lightdistance, playerlightdistance) - lightradius * 0.5) / 500) / max(0.5, lightintensity)) * (lightconverted * 5 + 1) - min(lightdisplacement / 5, 10)";

		/// Redraw budget exprtk formula per frame (in milliseconds).
		std::string RedrawBudgetFormula = "1 + isinterior";

		// --- Contribution-based caster culling ---

		/// Culls casters below this camera-relative screen size (radius / distance-to-viewer,
		/// NOT angular size relative to the light itself) (0 disables).
		float CasterCullAngularMin = 0.0f;

		/// Converts lights whose overall on-screen relevance is below this floor to non-shadow (0 disables).
		float ShadowImpactFloor = 0.0f;

		// --- Importance scheduling curve ---

		/// Redraw interval multiplier applied to high-importance lights.
		float ImportanceMinScale = 0.05f;

		/// Redraw interval multiplier applied to low-importance lights.
		float ImportanceMaxScale = 2.0f;

		/// Hard ceiling (frames) on redraw interval, applied after every term --
		/// those reorder the budget but never bound it. Floor of 1 closes a
		/// tie-window where RedrawIntervalFormula's displacement tail computes 0.
		float RedrawIntervalMaxFrames = 20.0f;

		/// Skips redraw for lights GPU-measured absent across a sustained
		/// streak. Every condition fails open (unmeasured/stale/saturated); requires the atlas.
		bool SkipZeroDemandRedraw = true;

		/// Stops redraw admission once `pending` runs out of DIRTY (schedDirty)
		/// candidates, instead of always spending the full budget -- see
		/// ShadowDemandSample::redrawDueGate for the dirty/clean partition.
		bool RedrawDueGateEnabled = true;

		/// Holds a light at a quarter-size tile class when the GPU measures it as lit on screen far less
		/// than the best-lit light.
		bool DemandTileCap = true;

		// --- Flicker-tolerant shadow caching ---

		/// Keeps a light's baked static shadow across flame-scale position and radius drift
		/// instead of rebaking, so flickering lights stop paying for static redraws.
		bool TolerantSplitCache = true;

		/// How the cached static shadow follows a flickering light; ignored when TolerantSplitCache is off.
		FlickerShadowModeEnum FlickerShadowMode = FlickerShadowModeEnum::Warped;

		/// Skips the GPU reprojection for a light whose shadow edge would move under a pixel
		/// on screen, or that is off screen, and copies the cached depth instead.
		bool WarpVisibilityGate = true;

		/// Skips the GPU reprojection for a light the GPU measures as unseen for many samples.
		bool WarpZeroDemandSkip = true;

		/// Scores spot lights by the frustum they light instead of by their emitter, and wakes
		/// them for the player only inside that frustum.
		bool SpotLitRegion = true;

		/// Ranks lights that reach the player first and lets one with no usable atlas tile (any, with the atlas off) past the redraw
		/// budget, and redraws seated lights still showing a moving body's last pose (the player's, or an on-screen character's) past
		/// it too, so shadows on bodies do not flicker.
		bool ProtectPlayerShadows = true;

		/// A light that falls outside the shadow count fades its shadow out before giving up its slot, and one given a slot again fades in.
		bool FadeShadowSwaps = true;

		/// Leaves out of a light's shadow the small parts of its own fixture that enclose its flame, such as a lantern's candle.
		bool SkipFlameEnclosure = true;
	};

	/// Legacy score formula strings kept for settings migration.
	inline constexpr const char* kLegacyScoreFormulas[] = {
		"lightradius * lightintensity / (1 + ((1 - lightneverfades) * lightdistance) / 1000) * (1 + max(0, 1 - lightframessincerender / 8) * 0.4) * (1 + lightisspot * lightspotvisible)",
	};

	NLOHMANN_JSON_SERIALIZE_ENUM(BudgetModeEnum,
		{ { BudgetModeEnum::Auto, 0 }, { BudgetModeEnum::Manual, 1 }, { BudgetModeEnum::Formula, 2 } })

	NLOHMANN_JSON_SERIALIZE_ENUM(FlickerShadowModeEnum,
		{ { FlickerShadowModeEnum::Live, 0 }, { FlickerShadowModeEnum::Pinned, 1 }, { FlickerShadowModeEnum::Warped, 2 } })

	NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
		Settings,
		Enabled,
		ShadowLightCount,
		ConvertedShadowSlots,
		AllowDrawNewLight,
		MaxRedrawPerFrame,
		BudgetMode,
		RedrawBudgetMs,
		ConvertExcessToNormal,
		PromoteNormalToShadow,
		MatchShadowToLightFade,
		ShadowAtlas,
		AtlasResolution,
		ForceEnablePortalStrictOmni,
		ForceEnablePortalStrictHemi,
		ForceEnablePortalStrictSpot,
		ScoreFormula,
		RedrawIntervalFormula,
		RedrawBudgetFormula,
		CasterCullAngularMin,
		ShadowImpactFloor,
		ImportanceMinScale,
		ImportanceMaxScale,
		RedrawIntervalMaxFrames,
		SkipZeroDemandRedraw,
		RedrawDueGateEnabled,
		DemandTileCap,
		TolerantSplitCache,
		FlickerShadowMode,
		WarpVisibilityGate,
		WarpZeroDemandSkip,
		SpotLitRegion,
		ProtectPlayerShadows,
		FadeShadowSwaps,
		SkipFlameEnclosure)

	/// Restart-gated hook toggles applied at boot.
	inline constexpr Util::Settings::RestartTable<Settings, 7> kRestartFields{ {
		UTIL_RESTART_FIELD(Settings, ConvertExcessToNormal, "Convert Excess Lights to Normal"),
		UTIL_RESTART_FIELD(Settings, PromoteNormalToShadow, "Promote Normal Lights to Shadow Casters"),
		UTIL_RESTART_FIELD(Settings, ForceEnablePortalStrictOmni, "Force Portal Strict on Omni Lights"),
		UTIL_RESTART_FIELD(Settings, ForceEnablePortalStrictHemi, "Force Portal Strict on Hemisphere Lights"),
		UTIL_RESTART_FIELD(Settings, ForceEnablePortalStrictSpot, "Force Portal Strict on Spot Lights"),
		UTIL_RESTART_FIELD(Settings, ShadowAtlas, "Shadow Atlas"),
		UTIL_RESTART_FIELD(Settings, AtlasResolution, "Atlas Resolution"),
	} };

	// -------------------------------------------------------------------------
	// Per-light schedule entry
	// -------------------------------------------------------------------------
	struct LightEntry
	{
		RE::BSShadowLight* Light{ nullptr };

		/// Sort key: LastDrawnFrame + computed interval. Lower = higher priority.
		double RedrawScore{ 0.0 };

		/// Last shadow draw frame, or a negative state while the slot has no usable shadow.
		int32_t LastDrawnFrame{ kUndrawnShadowFrame };

		/// Util::GetNowSecs() at first-ever render in this slot -- start of the
		/// fade-in ramp. -1 = complete/n-a. Wall-clock (not frame count) so ramp
		/// duration is fps-independent; set once when LastDrawnFrame leaves -1.
		double FadeStartSeconds{ -1.0 };

		/// Util::GetNowSecs() when the light fell outside the shadow count while holding this slot -- start of its fade-out; -1 = not leaving.
		double ReleaseStartSeconds{ -1.0 };

		/// Starts the fade-in at the next redraw admission: a light given this slot after it had none.
		bool fadeOnAdmit{ false };

		/// Set each frame by scheduler; consumed by render hook.
		bool RedrawFrame{ false };

		/// Slot index in LightContainer array.
		int32_t Index{ -1 };

		/// World position of light at last rendered shadow map frame.
		RE::NiPoint3 lastRenderedPos{ 0.0f, 0.0f, 0.0f };

		/// Consecutive frames budget has requested a larger tile class.
		uint16_t promoteStreak{ 0 };

		/// Contribution-weighted importance score from last scheduling frame.
		float lastImportance{ 0.0f };

		/// True if shadow content changed since last render. Eligibility signal,
		/// not priority -- partitions ahead of RedrawScore in ShadowScheduler.cpp's `pending` sort.
		bool schedDirty{ false };

		/// The light reaches the player: ranked first and exempt from the redraw budget.
		bool playerProtected{ false };

		/// Last frame another actor within reach changed shape: a tile sampled before it shows that body's old pose.
		int32_t actorMotionFrame{ -1 };

		/// Consecutive frames read dirty without redraw admission (stop-motion
		/// metric). FROZEN while skippedThisFrame, so occlusion isn't read as starvation.
		uint16_t dirtyStallFrames{ 0 };

		/// Set by AdmitRedraw on every admission; consumed by the next scoring pass
		/// to tell "tile still invalid after a real attempt" (a failure) apart from
		/// "never attempted yet" (not a failure) -- see the tileInvalid backoff.
		bool awaitingTileResult{ false };
		/// Consecutive admissions that left the tile invalid. Geometric backoff
		/// input; 0 means no active backoff.
		int32_t tileFailStreak{ 0 };
		/// Frame the forced-due clamp resumes; -1 while no backoff is active.
		int32_t tileRetryFrame{ -1 };

		/// Set when removed from `pending` by the sleep or demand skip, not by
		/// exhausted budget -- distinguishes "never a candidate" from "lost the
		/// budget race" for dirtyStallFrames above.
		bool skippedThisFrame{ false };

		/// Hash of shadow scene at most recent successful redraw.
		std::uint64_t lastGeomHash{ 0 };

		/// Hash computed for current frame's scoring pass.
		std::uint64_t pendingGeomHash{ 0 };

		/// Result cache for ComputeShadowGeomHash.
		std::uint64_t cachedPendingGeomHash{ 0 };
		int32_t lastHashComputeFrame{ -1 };
		uint32_t lastHashGeomListSize{ 0 };
		/// Skinned casters counted by the same cached geomList walk.
		uint32_t cachedSkinnedCasters{ 0 };

		/// Tile scale slot content was rasterized at.
		float renderedScale{ 1.0f };

		/// Tile scale scheduler desires for next redraw.
		float pendingScale{ 1.0f };

		/// pendingScale value a scale-change event was already counted for.
		float countedScaleEvent{ 0.0f };

		/// pendingScale value a redundant-promotion event was already counted for.
		float countedPromotionRedundantEvent{ 0.0f };

		/// Importance-domain class before atlas capacity clamp.
		float desiredScale{ 1.0f };

		/// Largest class atlas rank budget affords this light.
		float budgetScale{ 1.0f };

		/// Priority score from last scheduling frame.
		double lastScore{ 0.0 };

		/// Consecutive demand samples at or below the skip epsilon. Per pool
		/// entry, not a light-pointer map -- recycled addresses would inherit a stale streak.
		uint32_t untouchedSamples{ 0 };

		/// ShadowDemandSample::sampleSerial the streak last advanced on.
		uint32_t lastDemandSerial{ 0 };

		float litSmoothed{ 0.0f };
		bool litCapped{ false };

		void Clear()
		{
			Light = nullptr;
			LastDrawnFrame = kUndrawnShadowFrame;
			FadeStartSeconds = -1.0;
			ReleaseStartSeconds = -1.0;
			fadeOnAdmit = false;
			RedrawFrame = false;
			lastRenderedPos = { 0.0f, 0.0f, 0.0f };
			lastImportance = 0.0f;
			playerProtected = false;
			actorMotionFrame = -1;
			lastGeomHash = 0;
			pendingGeomHash = 0;
			cachedPendingGeomHash = 0;
			lastHashComputeFrame = -1;
			lastHashGeomListSize = 0;
			cachedSkinnedCasters = 0;
			renderedScale = 1.0f;
			pendingScale = 1.0f;
			countedScaleEvent = 0.0f;
			countedPromotionRedundantEvent = 0.0f;
			desiredScale = 1.0f;
			budgetScale = 1.0f;
			lastScore = 0.0;
			untouchedSamples = 0;
			lastDemandSerial = 0;
			litSmoothed = 0.0f;
			litCapped = false;
			// Slot-reuse hazard: a stale promoteStreak would let a new
			// occupant promote on its first eligible frame.
			promoteStreak = 0;
			dirtyStallFrames = 0;
			skippedThisFrame = false;
			awaitingTileResult = false;
			tileFailStreak = 0;
			tileRetryFrame = -1;
		}
	};

	// -------------------------------------------------------------------------
	// Container for the active light pool
	// -------------------------------------------------------------------------
	struct LightContainer
	{
		LightEntry* Lights{ nullptr };

		/// True when index 0 is directional sun (always active).
		bool Sun{ false };

		/// Total allocated slots (ShadowLightCount + ConvertedShadowSlots).
		int32_t Size{ 0 };

		/// Returns first free shadow-caster slot index, or -1 if full.
		int32_t FindFreeIndex(bool shadowSlot, int32_t shadowCount, int32_t convertCount) const;

		/// Returns index of light pointer in shadow-caster range, or -1.
		int32_t FindLight(RE::BSShadowLight* light, int32_t shadowCount) const;

		/// First pool index of point-light range (1 if Sun=true, 0 otherwise).
		int32_t PointLightFirst() const { return Sun ? 1 : 0; }

		/// Exclusive upper bound pool index for point-light range iteration.
		int32_t PointLightEnd(int32_t shadowCount) const { return PointLightFirst() + shadowCount; }
	};

	// -------------------------------------------------------------------------
	// Per-light GPU timing tracker (sliding-window average over 8 frames)
	// -------------------------------------------------------------------------
	static constexpr int kBudgetWindowSize = 8;

	struct BudgetEntry
	{
		uint64_t Key{ 0 };
		uint32_t Tracked[kBudgetWindowSize]{};  ///< Ring buffer of per-frame µs costs.
		int32_t TrackedCount{ 0 };
		int32_t LastTrackedHelper{ -1 };
		uint32_t Progress{ 0 };  ///< Accumulated step-0 cost awaiting step-1.
		int32_t Current{ 0 };    ///< Rolling sum of Tracked[].

		void BeginStep(int32_t step);
		void EndStep(int32_t step, int32_t helperCounter);

		/// Commits one measured render cost (µs) into the ring; used by the
		/// deferred GPU-timestamp path, which resolves several frames later.
		void CommitCost(uint32_t costUs, int32_t helperCounter);

		/// Microseconds since the matching BeginStep, without committing.
		uint32_t ElapsedSinceBeginUs() const;

		/// Returns true when the entry hasn't been updated in ~600 scheduler ticks.
		bool IsExpired(int32_t helperCounter) const;

	private:
		int64_t _startTime{ 0 };
	};

	/// D3D11 timestamp machinery for per-light GPU render cost (defined in
	/// ShadowBudget.cpp); pimpl keeps the public header free of query plumbing.
	struct BudgetGpuTimer;

	struct BudgetTracker
	{
		BudgetTracker();
		~BudgetTracker();

		void Begin(int32_t step);
		void BeginLight(RE::BSShadowLight* light, int32_t step);
		void EndLight(RE::BSShadowLight* light, int32_t step);

		/// Brackets the shadow render pass for GPU cost measurement (one
		/// disjoint timestamp batch/frame); Step-1 BeginLight/EndLight pairs
		/// inside are GPU-timed, committing async a few frames later. Falls back
		/// to CPU (QPC) timing when queries are unavailable/disjoint. Render thread only.
		void BeginRenderBatch();
		void EndRenderBatch();

		/// Returns estimated render cost (µs) for a light.
		/// Falls back to the mean of all tracked lights for unseen lights.
		int32_t GetCost(RE::BSShadowLight* light) const;

		/// Returns the mean GPU cost (µs) averaged over all currently tracked lights.
		int32_t GetAverageCostUs() const;

	private:
		int32_t _counter{ 0 };
		std::unordered_map<uint64_t, std::unique_ptr<BudgetEntry>> _map;
		std::unique_ptr<BudgetGpuTimer> _gpu;

		void CleanupExpired();
		void CommitResolved(uint64_t key, uint32_t costUs);

		friend struct BudgetGpuTimer;
	};

	// -------------------------------------------------------------------------
	// Per-slot visualization metadata (filled by LLF::CopyShadowLightData)
	// -------------------------------------------------------------------------
	struct ShadowSlotInfo
	{
		uint32_t type = 0;       ///< Shadow type: 0=spot/frustum, 1=hemisphere, 2=omnidirectional
		float range = 0.0f;      ///< Light range (world units) -- radius for point lights, cone distance for spots
		bool valid = false;      ///< true when this slot was written this frame
		uintptr_t lightKey = 0;  ///< Light object pointer (stable key for suppression)
		/// Final uploaded ShadowParam.y: >0 valid radius, 0 safe-lit sentinel
		/// (empty descriptors or missing atlas tile), <0 suppression sentinel.
		float paramY = 0.0f;
		/// Owner reference's display name (falls back to the light node's
		/// scenegraph name, then form ID) so a table row identifies the light.
		std::string name;
	};

	/// Resets slot metadata for a new frame.  Call at the start of CopyShadowLightData.
	void BeginSlotFrame(uint32_t slotCount);

	/// Records metadata for one filled shadow slot.
	void RecordSlot(uint32_t depthSlot, const ShadowSlotInfo& info);

	/// Queues a one-shot DDS dump of the shadow atlas plus a slot-manifest
	/// JSON to CommunityShaders/Captures, serviced by the render thread's next
	/// pass -- ground truth for tile contents without a RenderDoc attach
	/// (which perturbs the pipeline). Thread-safe; no-op while atlas is inactive.
	void RequestAtlasDump();
	/// Arms the multi-frame shadow recorder (frames clamped to [1,600]);
	/// with a_slot >= 0 also records that light's visited caster set and,
	/// for frames <= 16, per-frame tile DDS dumps. One JSON on completion.
	void RequestShadowFrameRecord(uint32_t a_frames, int32_t a_slot);

	/// Returns true if the light with this pointer key has been suppressed by the user.
	/// Includes implicit suppression from solo mode (every key except the soloed one).
	bool IsSuppressed(uintptr_t lightKey);

	/// Returns true if any lights are currently suppressed (explicit or via solo).
	bool HasSuppressedLights();

	/// True if any debug override is active (suppress/pin/solo). Keeps the
	/// LLF overlay's visibility gate open even without visualisation modes or ShowShadowOverlay.
	bool HasAnyOverrides();

	/// How a pose refresh walked: the movers alone, or the full walk because of the reason named.
	enum class MoverWalk : uint8_t
	{
		kMovers,
		kStaleList,
		kUnrooted,
		kSceneChanged,
		kNoRoots,
		kCount
	};

	// -------------------------------------------------------------------------
	// Scheduling diagnostics snapshot (headless inspection via devbench
	// `inspect kind=llfshadows`); filled only while settings are open or requested, to skip the hot path otherwise.
	// -------------------------------------------------------------------------
	struct SchedSnapshot
	{
		bool valid = false;      ///< false until at least one pass has filled it
		uint32_t frame = 0;      ///< render frame the snapshot was taken on
		int total = 0;           ///< candidates examined this pass
		int chosen = 0;          ///< picked as shadow casters
		int excess = 0;          ///< over the shadow-caster budget
		int invalidCamera = 0;   ///< rejected by the engine UpdateCamera test
		int invalidPortal = 0;   ///< portal-graph unreachable
		int invalidFrustum = 0;  ///< off-screen / beyond shadow-cull distance
		int invalidLod = 0;      ///< past the light's LOD fade-out distance
		int invalidOther = 0;    ///< UpdateCamera failure, neither frustum nor LOD
		int slotsInUse = 0;      ///< occupied shadow slots at pass end
		/// Per non-chosen light: (light pointer, demotion-reason byte). Name via SchedReasonName().
		std::vector<std::pair<uintptr_t, uint8_t>> demoted;

		/// Independent visibility audit per candidate light: the engine verdict next to a
		/// sphere-versus-camera-frustum test computed from the published view-projection.
		struct LightVisibility
		{
			uintptr_t light = 0;
			bool chosen = false;
			bool engineCulled = false;           ///< UpdateCamera rejected it (frustum, LOD or other)
			uint32_t frustrumCull = 0;           ///< raw engine flag after UpdateCamera; 0xff for every rejection
			float lodDimmer = 1.0f;              ///< engine LOD fade multiplier
			float distance = 0.0f;               ///< light centre to the nearest eye
			float radius = 0.0f;                 ///< light radius
			bool ownInFrustum = false;           ///< sphere touches any eye's side planes and is not wholly behind its eye plane
			bool cameraHold = false;             ///< kept by the exit-streak hysteresis after leaving view
			bool hidden = false;                 ///< engine rejected it because the NiLight is hidden
			bool shadowDistanceCulled = false;   ///< engine rejected it past the shadow distance
			bool frustumCulled = false;          ///< engine sphere-versus-frustum test failed
			std::string name;                    ///< NiLight node name
			float x = 0.0f, y = 0.0f, z = 0.0f;  ///< light centre, camera-relative (nearest eye)
		};
		std::vector<LightVisibility> visibility;

		/// Per occupied point-light pool slot: tile classing and atlas
		/// placement, for headless assertion of the variable-resolution path.
		struct SlotState
		{
			int index = 0;  ///< pool slot (== kSHADOWMAPS slice / atlas slot key)
			uintptr_t light = 0;
			float importance = 0.0f;  ///< raw importance from the last scoring pass
			double score = 0.0;       ///< unified priority (ScoreFormula) that ranked this light
			float desiredScale = 1.0f;
			float budgetScale = 1.0f;
			float pendingScale = 1.0f;
			float renderedScale = 1.0f;
			uint32_t demandMax = 0;
			uint32_t untouchedSamples = 0;
			uint32_t litMax = 0;   ///< needs Shadow Demand Instrumentation
			uint32_t litTile = 0;  ///< needs Shadow Demand Instrumentation
			uint32_t litSum = 0;
			uint32_t litReason = 0;
			float litSmoothed = 0.0f;
			bool litCapped = false;
			uint32_t tileX = 0;  ///< atlas texels; tileSize 0 = no atlas tile
			uint32_t tileY = 0;
			uint32_t tileSize = 0;
			bool tileContentValid = false;
			// Read-side outcome from the last upload: paramY is the decisive
			// sentinel (>0 shadows, 0 forced lit, <0 forced dark); a healthy tile
			// with paramY 0 means the descriptor/upload stage bailed.
			float uploadParamY = 0.0f;
			float uploadRange = 0.0f;
			bool uploadRecorded = false;  ///< slot record written this frame
			bool suppressed = false;
			bool promoted = false;          ///< light was promoted to shadow caster (s_shadowConvert)
			bool redrawnThisFrame = false;  ///< RedrawFrame this frame -- did it actually redraw
			bool schedDirty = false;        ///< eligibility signal the due-gate partitions on
			uint16_t dirtyStallFrames = 0;  ///< consecutive dirty-but-unadmitted frames
			double redrawScore = 0.0;       ///< diagnostic: due-gate deadline (frame units)
			int32_t lastDrawnFrame = -1;    ///< diagnostic: frame this light was last actually redrawn (-1 = never)
			bool cameraHold = false;        ///< UpdateCamera failed this frame; slot/tile protected, not redrawn
			/// Engine's own caster count (BSShadowLight::geomList.size()); zero
			/// means genuinely no known caster geometry, not a stale tile.
			uint32_t geomListSize = 0;
			/// staticValid+staticEmpty together flag a zero-caster bake -- the only
			/// signal distinguishing it from a genuinely rendered tile (both read tileContentValid=true).
			bool staticValid = false;
			bool staticEmpty = false;
		};
		std::vector<SlotState> slots;

		// Atlas summary; all zero while the atlas is inactive.
		uint32_t atlasDim = 0;
		uint32_t atlasCapacityCells = 0;
		float atlasOccupancy = 0.0f;
		uint64_t atlasVramBytes = 0;
		uint32_t atlasTileReallocs = 0;        ///< cumulative class-change reallocs (cache health)
		uint32_t atlasOwnerInvalidations = 0;  ///< cumulative slot-reassignment content drops
		uint32_t atlasAllocDenied = 0;         ///< cumulative EnsureSlotTile calls that couldn't grant the request
		float baseTileTexels = 2048.0f;        ///< scale=1.0 reference size; classes histogram divides by this
		uint32_t cpuAccumUsAvg = 0;            ///< CPU-only avg per Accumulate (cull walk + appends)
		uint32_t cpuSubmitUsAvg = 0;           ///< CPU-only avg per Render (pass setup + submission)
		uint32_t cpuEnableUsAvg = 0;           ///< CPU-only avg per EnableLight (setup + SafeEnableAndValidate)

		// Budget-tracker aggregates (GPU timestamps): the REST perf A/B
		// reads these instead of needing an external profiler attach.
		int32_t avgLightCostUs = 0;       ///< mean measured GPU cost per caster
		float avgRedrawsPerFrame = 0.0f;  ///< rolling mean of casters redrawn per frame

		/// Cumulative StaticOnly re-bakes since load -- a bake re-rasterizes the
		/// whole static caster set into its cache tile, so differencing this run
		/// measures the rebuild cost per-frame savings are netted against.
		uint64_t staticBakesTotal = 0;

		/// Cumulative pass-chain guard activity during SCM shadow renders: chains checked, calls skipped for a
		/// cycle or an unreadable link, and chains too long to prove either way (allowed through).
		uint64_t passGuardChecksTotal = 0;
		uint64_t passGuardCycleSkipsTotal = 0;
		uint64_t passGuardFaultSkipsTotal = 0;
		uint64_t passGuardCapExceededTotal = 0;
		uint64_t passGuardCycleRepairsTotal = 0;

		/// Lights accumulated and then not rendered, and renders skipped outright, by
		/// reason (session reset, portal rebuild, teardown wait, teardown race).
		uint64_t staleAccumulatesTotal = 0;
		uint64_t staleAfterRenderSkipTotal = 0;
		uint64_t stalePassClearsTotal = 0;
		uint64_t renderSkipsByReason[4] = {};

		/// Registrations checked and rings found at registration (only while the registration trace is on).
		uint64_t passRegChecksTotal = 0;
		uint64_t passRegRingsTotal = 0;

		/// The subsets of stale accumulates, in-place repairs and registration rings that involved a promoted light.
		uint64_t stalePromotedTotal = 0;
		uint64_t passGuardRepairsPromotedTotal = 0;
		uint64_t passRegRingsPromotedTotal = 0;
		/// Cumulative accumulates by CasterPass (All, StaticOnly, DynamicOnly); DynamicOnly over the sum is the split-cache hit ratio.
		uint64_t splitAccumByMode[3] = {};
		/// Cumulative pose refreshes that walked only the movers, then those that fell back to the full walk because the
		/// mover list was stale, a mover had no reference, the scene's casters changed, or no mover reached the light.
		uint64_t moverWalkByOutcome[static_cast<size_t>(MoverWalk::kCount)] = {};
		/// Cumulative permanent split exclusions by trigger, and bakes retired before any cache reuse.
		uint64_t splitLatchMismatchTotal = 0;
		uint64_t splitLatchWindowTotal = 0;
		uint64_t splitLatchRetryTotal = 0;
		uint64_t splitWastedBakesTotal = 0;

		/// Redraws a resolution promotion forced, and demotions skipped because the
		/// retained tile already holds the requested content. Each counts once per
		/// scale-change event, not once per frame the change stays pending.
		uint64_t scalePromotionRedraws = 0;
		uint64_t scaleDemotionRedrawsAvoided = 0;
		/// Promotions the previous `pendingScale > renderedScale` rule dirtied although
		/// the retained tile already held the requested class.
		uint64_t scalePromotionRedundantAvoided = 0;
		/// Converted-light engine re-enables run versus skipped as unchanged.
		uint64_t convertReEnableRun = 0;
		uint64_t convertReEnableSkipped = 0;
		uint32_t originPinnedLights = 0;
		uint32_t warpsRun = 0;
		uint32_t warpsSkippedSubPixel = 0;
		uint32_t warpsSkippedOffscreen = 0;
		uint32_t warpsSkippedNoDemand = 0;
		uint64_t convertReEnableToleranceSkipped = 0;  ///< subset of convertReEnableSkipped taken on flicker-scale drift
		uint32_t convertedLights = 0;                  ///< lights currently converted to normal lights
		uint32_t convertedStrictLights = 0;            ///< of those, lights using strict portal membership

		/// Cumulative s_pendingCellReset drains since load -- diagnoses whether
		/// cell-grid-shift invalidation fires only on zone transitions or also on ordinary movement.
		uint64_t cellResetsTotal = 0;

		/// Cumulative ordered appends drawn unsorted for free-pool exhaustion (see
		/// s_cullPoolDropTotal).
		uint64_t cullPoolDropsTotal = 0;

		/// Cumulative casters dropped by the angular-size contribution cull (see
		/// s_casterCullTotal) -- climbing during flicker signals a starved
		/// accumulate the geomList.empty() guard alone can't see.
		uint64_t casterCullDropsTotal = 0;

		/// Front-hemisphere reassignments (s_hemisphereReassignTotal).
		uint64_t hemisphereReassignTotal = 0;

		/// Caster appends by destination list; frontAppendTotal is the front pass's
		/// caster count, so the fix's effect is readable without RenderDoc.
		uint64_t frontAppendTotal = 0;
		uint64_t backOnlyAppendTotal = 0;
		/// Wholly-behind casters dropped because the light has no back hemisphere.
		uint64_t hemisphereDropTotal = 0;
		uint64_t passlessCasterSkipTotal = 0;      ///< casters skipped because the engine emits no shadow-map pass for them
		uint64_t flameHolderSkipTotal = 0;         ///< casters skipped as the small part holding their own light's flame
		uint64_t passlessCasterSkipByReason[5]{};  ///< no-shadow shader, refraction, alpha blend, faded

		/// Redraws elided by the empty-dynamic sleep skip (chosen light whose
		/// valid static bake saw no movers) -- this pass and cumulative, the direct measure of the early-out's savings.
		int sleepSkips = 0;
		uint64_t sleepSkipsTotal = 0;

		/// Redraws skipped by the zero-demand gate this frame, and since load.
		int demandSkips = 0;
		uint64_t demandSkipsTotal = 0;

		/// Player-protected lights this frame and since load; redraws forced past the configured
		/// budget or per-frame cap; protected lights that still lost a shadow slot to the cap.
		int playerProtected = 0;
		uint64_t playerProtectedTotal = 0;
		int playerForcedPastBudget = 0;
		uint64_t playerForcedPastBudgetTotal = 0;
		int playerProtectedExcess = 0;
		uint64_t playerProtectedExcessTotal = 0;

		/// High-water occupancy of the engine's global 512-slot alpha
		/// GeometryGroup array, and requests refused at that ceiling -- a non-zero
		/// drop count means capacity was hit, which without the guard crashes, not degrades.
		uint32_t alphaGroupPeak = 0;
		uint64_t alphaGroupDrops = 0;

		/// Zero-demand-skip audit (populated only while LLF shadow demand
		/// instrumentation is on). Q1 is a correctness finding expected to read
		/// zero; Q2 is a capacity finding expected to be large -- never the same measurement.
		int frustumAuditCandidates = 0;      ///< Q1 candidates the oracle evaluated
		int frustumAuditKeptOut = 0;         ///< engine kept a light whose sphere is out (quadrant C)
		int frustumAuditSuspects = 0;        ///< quadrant C sustained past the persistence gate
		int demandSlotted = 0;               ///< Q2 slotted lights with a demand reading
		int demandZero = 0;                  ///< of those, per-tile max == 0
		int demandSubTap = 0;                ///< zero-demand lights whose footprint is under the tap pitch
		int demandSkipEligible = 0;          ///< SkipZeroDemandRedraw would have skipped these (ceiling on any win)
		int demandSwapIn = 0;                ///< admitted only in the counterfactual
		int demandSwapInAboveEps = 0;        ///< of those, demand above the epsilon (a real quality win)
		int demandRedrawsSaved = 0;          ///< real admissions minus counterfactual admissions
		bool demandBudgetSaturated = false;  ///< the real budget loop exited on an exhausted budget
		bool demandPhase1Enabled = false;    ///< demand tiebreaker was live during this measurement
		/// SkipZeroDemandRedraw during this measurement. Load-bearing for reading
		/// Q2: with the skip live the counterfactual is the real run, so swapIn and
		/// redrawsSaved read zero by construction while demandSkips carries the work.
		bool demandSkipActive = false;
		uint64_t demandSkipEligibleTotal = 0;
		uint64_t demandSwapInTotal = 0;
		uint64_t demandRedrawsSavedTotal = 0;

		/// Stop-motion metric: this frame's pool-wide max consecutive
		/// dirty-but-unadmitted streak (LightEntry::dirtyStallFrames).
		int stallMax = 0;
		int stallWorstSlot = -1;
		double demandRatio = 0.0;  ///< Sum(1/effective redraw delay) over `pending`
	};

	/// Requests and returns the latest scheduling-diagnostics snapshot.
	/// Thread-safe (off render thread); primes the scheduler for a short
	/// window, so the first call after idle may return valid==false -- poll again.
	SchedSnapshot RequestSchedSnapshot();

	/// Stable lowercase name for a demotion-reason byte (SchedSnapshot::demoted.second):
	/// "portal" | "frustum" | "lod" | "excess" | "other" | "none".
	const char* SchedReasonName(uint8_t reason);

	// -------------------------------------------------------------------------
	// Debugging override API
	// -------------------------------------------------------------------------
	bool IsPinnedShadow(uintptr_t lightKey);
	bool IsPinnedConvert(uintptr_t lightKey);

	void SetPinnedShadow(uintptr_t lightKey, bool pinned);
	void SetPinnedConvert(uintptr_t lightKey, bool pinned);

	/// Whether the pool light's shadow origin is pinned at its bake pose this frame, and how far
	/// the live light has drifted from it. False when the light renders at its live pose.
	bool GetOriginPinState(uintptr_t lightKey, float& driftUnitsOut);
	/// How a cached shadow follows a flickering light: 0 live origin with the plain static copy,
	/// 1 shadow origin pinned at the bake pose, 2 cached tile reprojected to the live origin.
	/// Needs the tolerant split cache.
	int GetFlickerMode();
	/// The engine's world-to-light matrix for shadow descriptor 0 and its inverse (row-major, 16 floats each).
	bool GetLightProjection(RE::BSShadowLight* light, float* projOut, float* invOut);
	/// World position of shadow descriptor 0's camera node: the origin the light's tile is rendered from.
	bool GetShadowCameraPos(RE::BSShadowLight* light, RE::NiPoint3& posOut);
	uintptr_t GetSoloLight();
	void SetSoloLight(uintptr_t lightKey);

	/// Shader resource view of the shadow atlas, null while the atlas is inactive.
	ID3D11ShaderResourceView* AtlasSRV();

	/// Mouse-hover key for the per-frame 3D light highlight pulse.
	uintptr_t GetHoveredLight();

	/// Light key forced to bright magenta, set from devbench so a capture shows every pixel one
	/// light reaches. 0 clears it.
	uintptr_t GetDebugHighlightLight();
	void SetDebugHighlightLight(uintptr_t lightKey);

	/// Drops last frame's hovered light and group before this frame's first light list draws; the menu and
	/// the overlay can both draw one, and the second must keep what the first found.
	void BeginHighlightFrame();

	/// Highlights lights selected by UI group hover.
	void AddHighlight(uintptr_t lightKey);
	bool IsHighlighted(uintptr_t lightKey);

	/// Lights culled by the Light Impact Floor this frame.
	void ClearBelowFloor();
	void AddBelowFloor(uintptr_t lightKey);
	bool IsBelowFloor(uintptr_t lightKey);

	/// Clears all manual debug overrides (pins, solo, suppress).
	void ClearAllOverrides();

	/// Returns number of shadow slots consumed this frame.
	uint32_t GetSlotUsage();

	/// Returns active shadow-casting lights with importance > 0.1.
	uint32_t GetHighImportanceCount();

	/// Read-only view of per-slot metadata for current frame.
	const std::vector<ShadowSlotInfo>& GetSlotInfos();

	/// Returns display name for a shadow type index (0=Spot, 1=Hemi, 2=Omni).
	const char* GetShadowTypeName(uint32_t type);

	/// Returns golden-ratio hue color for shadow-map slot as an ImVec4.
	ImVec4 ShadowSlotHueColor(uint32_t slotIdx);

	/// Draws the interactive shadow caster UI table.
	void DrawShadowLightTable(bool compact, bool showColor, bool sceneOnly = false, bool readOnly = false);

	/// Draws active caster capacity summary for settings menu and overlay header.
	void DrawShadowSummary(uint32_t clusterCount, uint32_t clusterMax, uint32_t shadowUnshadowedLightCount);

	// -------------------------------------------------------------------------
	// Public API
	// -------------------------------------------------------------------------

	/// Allocates light container and initializes scheduler state from settings.
	void Init(const Settings& settings);

	/// Installs scheduler game hooks.
	void Install(const Settings& settings);

	/// Per-frame update for installed slot counts and setting changes.
	void Update(const Settings& settings, RE::ShadowSceneNode* shadowSceneNode,
		RE::NiCamera* worldCamera);

	/// Resets transient pool entries and session overrides on scene transitions.
	void ResetSession();

	/// Installs teardown and queue guards for the engine's own shadow scheduler.
	void InstallEngineShadowGuards();

	/// Marks outstanding shadow batches stale without touching the departing scene.
	void InvalidateEngineShadowBatches();

	/// True while a scene change is invalidating queued engine shadow draws.
	bool EngineShadowResetPending();

	/// Whether the scene's portal graph has rooms, or nothing while there is no graph or a cell change is replacing it.
	std::optional<bool> PortalGraphHasRooms(const RE::ShadowSceneNode& node);

	/// True on the thread driving a shadow light's Render(); render-pass hooks validate pass chains only inside it.
	bool InShadowRenderWindow();

	/// True when the pass chains reachable from `head` are cyclic or unreadable and the engine call must be
	/// skipped: its walk of them would never return. Always false outside the render window.
	bool RejectCyclicPassChain(const RE::BSRenderPass* head);

	/// Forces the next `count` guard checks to report a cycle, exercising the skip path without a real ring.
	void ForcePassGuardTrips(uint32_t count);

	/// Closes a real ring on the chain of each of the next `count` checked passes, so detection and repair run on live passes.
	void ForcePassGuardRings(uint32_t count);

	/// Enables checking every BSBatchRenderer pass registration for a ring, logging the creating call stack.
	void SetPassRegistrationTrace(bool enabled);

	/// Releases the static depth-copy shaders for recompilation.
	void ClearAtlasShaders();

	/// Publishes this frame's GPU-measured per-slot screen-visibility demand for
	/// the redraw scheduler to read. Call once per frame before Update().
	void SetShadowDemand(const ShadowDemandSample& sample);

	/// Returns read-only view of active light pool.
	const LightContainer& GetLights();

	/// True when SCM owns shadow scheduling (enabled at boot, no external conflict).
	bool IsActive();

	/// Whether casters parented under an actor are always classified dynamic (runtime A/B flag, default on).
	bool GetActorAttachedDynamic();
	void SetActorAttachedDynamic(bool a_value);

	/// Returns kSHADOWMAPS texture-array slot slice index for a light, or -1.
	int32_t GetShadowSlot(RE::BSShadowLight* light);

	/// Returns tile scale slot content was last rasterized at.
	float GetRenderedTileScale(int32_t poolSlot);

	/// Returns [0,1] shadow fade-in blend: 0 just after first gaining a
	/// shadow, ramping to 1 over kShadowFadeInSeconds wall-clock time (1.0 if no active fade).
	float GetShadowFadeAlpha(int32_t poolSlot);

	/// Visits shadow lights currently demoted to non-shadow rendering.
	void ForEachConvertedLight(const std::function<void(RE::BSShadowLight*)>& visitor);

	/// Draws scheduler execution statistics.
	void DrawShadowSchedulerStats();

	/// Draws per-mode overlay info for shadow-related visualization modes.
	void DrawOverlayShadowModeInfo(uint32_t mode, uint32_t shadowUnshadowedLightCount, uint32_t totalLightCount);

	/// Appends hover tooltip text for shadow visualization modes.
	void DrawVisualisationTooltipShadowModes();

	/// Draws ImGui settings panel for shadow caster scheduler.
	void DrawSettings(Settings& settings, float& softShadowScale);

	/// Draws the Quality/Balanced/Performance caster-cull preset buttons only.
	void DrawImpactCullPresetButtons(Settings& settings);

	/// Draws the raw caster cull angular / impact floor sliders only.
	void DrawImpactCullSliders(Settings& settings);

	/// Draws caster cull and impact floor UI controls (presets + sliders together).
	void DrawImpactCullControls(Settings& settings);

	/// Loads Skyrim INI preferences owned by SCM.
	void LoadINISettings();

	/// Saves edited Skyrim INI preferences to user Documents folder.
	void SaveINISettings();

}
