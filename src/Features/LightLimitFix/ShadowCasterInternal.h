// ShadowCasterInternal.h
// Shared internal state for ShadowCasterManager implementation.

#pragma once

#include <array>
#include <atomic>
#include <mutex>
#include <optional>
#include <set>
#include <shared_mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <imgui.h>

#include "PassChainGuard.h"
#include "ShadowCasterManager.h"
#include "Utils/BootSnapshot.h"

namespace ShadowCasterManager
{
	/// Prunes map if size exceeds cap to bound memory consumption.
	template <class Map>
	inline void PruneIfOversized(Map& map, size_t cap)
	{
		if (map.size() > cap)
			map.clear();
	}

	// ---------------------------------------------------------------------
	// Core scheduler state (definitions in ShadowCasterManager.cpp)
	// -------------------------------------------------------------------------

	extern Settings s_settings;
	extern LightContainer s_lights;
	extern BudgetTracker s_budget;

	/// True while a flickering light keeps its baked static shadow across small pose drift.
	inline bool TolerantSplit() { return s_settings.TolerantSplitCache; }

	/// The placed reference a scene object belongs to, as T, or null. SEH-guarded: GetUserData walks NiAVObject::parent, which is
	/// not refcounted and can dangle during scene teardown.
	template <class T>
	T* OwnerAs(const RE::NiAVObject* a_object) noexcept
	{
		__try {
			auto* ref = a_object->GetUserData();
			return ref ? ref->As<T>() : nullptr;
		} __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
		}
		return nullptr;
	}

	// External conflict detection
	extern bool s_externalConflict;
	extern std::string s_conflictMessage;

	// Width of vanilla shadow-caster bitmasks.
	inline constexpr uint32_t kShadowMaskBits = 32u;

	// Rolling redraw / budget history window for UI statistics.
	inline constexpr int kRedrawHistorySize = 128;
	extern int32_t s_redrawHistory[kRedrawHistorySize];
	extern int32_t s_redrawHistoryPos;
	extern int32_t s_redrawSum;
	extern int32_t s_budgetHistory[kRedrawHistorySize];
	extern int32_t s_budgetHistoryPos;
	extern int64_t s_budgetSum;

	// Frame-time tracking used by formula parameters and UI stats.
	inline constexpr int kFrameWindow = 120;
	extern float s_ftRing[kFrameWindow];
	extern int s_ftHead;
	extern int s_ftCount;
	extern float s_ftEMA;
	extern int s_stableFrames;
	extern float s_autoBudgetMs;

	// Headroom thresholds for shared frame-state diagnostic.
	inline constexpr float kFrameHeadroomDeadZoneMs = 0.3f;
	inline constexpr float kFrameHeadroomSafetyMs = 0.5f;

	// Budget tracking for UI display
	extern int32_t s_redrawnLightsThisFrame;
	extern int32_t s_totalShadowLightsThisFrame;
	extern uint32_t s_highImportanceLightCount;
	extern float s_redrawnLightsSmoothed;

	// Raw per-slot tile maxima plus the per-sample validity metadata the
	// consecutive-sample streak needs.
	extern ShadowDemandSample s_shadowDemand;

	// Raw accumulator units (1024 == 1.0 demand) at/below which a slot counts as untouched.
	// demandWeight = luminance*fade*atten, so this is an attenuation floor after brightness --
	// a much higher floor would reject dim lights regardless of visibility.
	inline constexpr uint32_t kDemandUntouchedMaxRaw = 16;

	// Consecutive below-floor samples before a light counts as absent. Must dwarf the
	// per-tile sample gap (one jittered tap per 64x64 tile) or flame-class lights flip
	// in/out of the skip. 240 is empirically A/B-validated -- do not shrink without new evidence.
	inline constexpr uint32_t kZeroDemandSkipStreak = 240;

	// Half of kZeroDemandSkipStreak -- earns the softer occluded-ceiling stretch, not the hard skip.
	// Derived, not independently tuned, so a devbench override of one moves both.
	inline constexpr uint32_t kOccludedStretchStreakDivisor = 2;

	// Wall-clock seconds to blend in a shadow after its caster gains a slot (new/promoted/recovered
	// light) -- softens the pop instead of an instant shadow on an already-visible light.
	inline constexpr float kShadowFadeInSeconds = 0.25f;

	// Wall-clock seconds a light that fell outside the shadow count keeps its slot while its shadow fades out.
	inline constexpr float kShadowFadeOutSeconds = 0.25f;

	// Occluded redraw ceiling = RedrawIntervalMaxFrames * this multiplier.
	inline constexpr float kOccludedRedrawMultiplier = 6.0f;

	// Drains older than this are stale: without the gate a wedged readback would
	// freeze the snapshot and let every light in it look permanently absent.
	inline constexpr uint64_t kDemandStaleFrames = 8;

	/// Diagnostic counters reset each scheduler frame for Tracy profiler reporting.
	struct SchedDiagCounters
	{
		int candidates_total = 0;
		int candidates_chosen = 0;
		int candidates_excess = 0;
		int candidates_invalid_camera = 0;
		int candidates_invalid_portal = 0;
		int candidates_invalid_frustum = 0;
		int candidates_invalid_lod = 0;
		int candidates_invalid_other = 0;
		int converted_invalid = 0;
		int converted_excess = 0;
		int disabled_invalid = 0;
		int disabled_excess = 0;
		int reconciliation_clears = 0;
		int slots_in_use = 0;
		int first_render_skips = 0;
		int sleep_skips = 0;
		int demand_skips = 0;
		int player_protected = 0;
		int player_forced_past_budget = 0;
		int player_protected_excess = 0;

		// Zero-demand-skip audit; see SchedSnapshot for the field meanings.
		int frustum_audit_candidates = 0;
		int frustum_audit_kept_out = 0;
		int frustum_audit_suspects = 0;
		int demand_slotted = 0;
		int demand_zero = 0;
		int demand_sub_tap = 0;
		int demand_skip_eligible = 0;
		int demand_swap_in = 0;
		int demand_swap_in_above_eps = 0;
		int demand_redraws_saved = 0;
		bool demand_budget_saturated = false;

		// Stop-motion metric (LightEntry::dirtyStallFrames): stall_max = worst pool-wide streak this frame;
		// demand_ratio = demanded redraws/frame across `pending`, vs admission capacity -- tuning vs overload.
		int stall_max = 0;
		int stall_over_threshold = 0;
		int stall_worst_slot = -1;
		double demand_ratio = 0.0;
	};
	extern SchedDiagCounters s_schedDiag;

	// Maximum ShadowLightCount supported by installed infrastructure.
	extern int32_t s_installedShadowLightCount;

	// Requested slot count passed to engine texture allocation.
	extern uint32_t s_requestedSlotCount;

	// Total kSHADOWMAPS texture-array capacity as actually allocated.
	extern uint32_t s_installedSlotCount;

	// True once verification result has been logged.
	extern bool s_slotCountLogged;

	// Active formula instances
	extern std::unique_ptr<FormulaHelper> s_formulaScore;
	extern std::unique_ptr<FormulaHelper> s_formulaRedrawInterval;
	extern std::unique_ptr<FormulaHelper> s_formulaRedrawBudget;

	/// Every input the engine's non-shadow EnableLight walk reads for one light;
	/// an unchanged snapshot means a repeat call would reproduce the same state.
	struct EnableInputs
	{
		RE::NiPoint3 translate;
		RE::NiMatrix3 rotate;
		float radius{ 0.0f };
		float fade{ 0.0f };
		bool fadedOut{ true };
		bool hidden{ false };
		bool dynamic{ false };
		bool portalStrict{ false };
		const void* portalGraph{ nullptr };
		std::uint32_t roomCount{ 0 };

		bool operator==(const EnableInputs& o) const;
	};

	// Lights converted to normal (non-shadow) lights for diffuse rendering
	struct ConvertedLight
	{
		RE::BSShadowLight* light;
		bool isNS;
		bool enableValid{ false };
		EnableInputs lastEnable{};
		std::uint32_t lastEnableFrame{ 0 };
		RE::NiLight* niLight{ nullptr };
	};
	extern std::vector<ConvertedLight> s_normalConvert;

	/// What a light refused for its rooms was last filed under them with, and since when it waits for its next filing.
	struct RefusedLight
	{
		std::optional<EnableInputs> filed;
		std::uint32_t waitFrame{ 0 };
		std::uint32_t refusedFrame{ 0 };
	};
	extern std::unordered_map<const RE::BSShadowLight*, RefusedLight> s_refusedLights;

	// Cell detach calls RemoveLight on a job thread while the main thread schedules, so every
	// s_normalConvert access takes this; engine calls stay outside it.
	extern std::shared_mutex s_normalConvertMutex;

	/// Copies the converted lights under the lock, holding a reference to each so a concurrent
	/// RemoveLight cannot free one while the caller iterates and calls into the engine.
	void SnapshotConvertedLights(std::vector<RE::NiPointer<RE::BSShadowLight>>& out);

	/// Number of converted lights, read under the lock.
	std::size_t ConvertedLightCount();
	extern std::set<RE::NiLight*> s_shadowConvert;
	extern std::set<RE::NiLight*> s_shadowConvertDescriptorInited;
	extern std::mutex s_shadowConvertMutex;

	// Set on engine bulk teardown to signal pending reset.
	extern std::atomic<bool> s_pendingSessionReset;

	// Set on ShadowSceneNode::ResetScene (cell-grid shift): a surviving light's static-bake cache
	// is keyed on caster geometry identity, which a cell swap can silently recycle.
	extern std::atomic<bool> s_pendingCellReset;

	// Protects portalGraph reads against scene transition resets.
	extern std::shared_mutex s_portalGraphMutex;
	inline PassChainGuard::ShadowSceneGate s_engineShadowScene;

	// Protects s_lights.Lights/Size against Update's pool resize (delete[]/new[] on a settings
	// change) racing a live scheduler or render pass reading s_lights.Lights[slot].
	extern std::shared_mutex s_lightsPoolMutex;

	// Synchronizes engine teardown with active shadow render passes.
	extern std::atomic<int> s_shadowFlushReaders;
	extern std::atomic<bool> s_teardownWaiting;

	// User light suppression set.
	extern std::unordered_set<uintptr_t> s_suppressedLights;

	// Manual debugging overrides
	extern std::unordered_set<uintptr_t> s_pinShadow;
	extern std::unordered_set<uintptr_t> s_pinConvert;
	extern uintptr_t s_soloLight;
	extern uintptr_t s_hoverLightKey;

	// ---------------------------------------------------------------------
	// Formula module (ShadowFormula.cpp)
	// ---------------------------------------------------------------------

	struct FormulaVarInfo
	{
		const char* name;
		const char* description;
		int32_t index;
	};

	// Authoritative list of formula variables for symbol registration and UI.
	inline constexpr FormulaVarInfo kFormulaVars[] = {
		{ "lightindex", "sequential index of this candidate light", kFormulaParam_LightIndex },
		{ "lightintensity", "NiLight fade/intensity", kFormulaParam_LightIntensity },
		{ "lightdistance", "camera-to-light distance (game units; 1 unit ~= 1.428 cm)", kFormulaParam_LightDistance },
		{ "lightradius", "light radius/range (game units; 1 unit ~= 1.428 cm)", kFormulaParam_LightRadius },
		{ "lightx", "light world X", kFormulaParam_LightX },
		{ "lighty", "light world Y", kFormulaParam_LightY },
		{ "lightz", "light world Z", kFormulaParam_LightZ },
		{ "lightr", "diffuse red", kFormulaParam_LightR },
		{ "lightg", "diffuse green", kFormulaParam_LightG },
		{ "lightb", "diffuse blue", kFormulaParam_LightB },
		{ "lightambientr", "ambient red", kFormulaParam_LightAmbientR },
		{ "lightambientg", "ambient green", kFormulaParam_LightAmbientG },
		{ "lightambientb", "ambient blue", kFormulaParam_LightAmbientB },
		{ "lightchosenlastframe", "1 if this light held a slot last frame", kFormulaParam_LightChosenLastFrame },
		{ "lightframessincerender", "frames since this light's slot was last actually rendered into the shadow atlas; 1e6 sentinel when never rendered or unassigned", kFormulaParam_LightFramesSinceRender },
		{ "lightneverfades", "1 if lodFade disabled (permanent light)", kFormulaParam_LightNeverFades },
		{ "lightportalstrict", "1 if portal-strict (always 1 for shadow casters)", kFormulaParam_LightPortalStrict },
		{ "lightns", "1 if promoted from normal light (PromoteNormalToShadow)", kFormulaParam_LightNS },
		{ "lightconverted", "1 if light is in the converted (non-shadow) slot range", kFormulaParam_LightConverted },
		{ "lightdisplacement", "distance this light moved since its last shadow map render (game units; 0 when not yet tracked or in score formula)", kFormulaParam_LightDisplacement },
		{ "playerlightdistance", "distance from the player character to the light (game units; falls back to lightdistance when player unavailable)", kFormulaParam_PlayerLightDistance },
		{ "lightisspot", "1 if this is a spot/frustum shadow light (BSShadowFrustumLight); 0 for omni / hemi / sun", kFormulaParam_LightIsSpot },
		{ "lightspotvisible", "1 if the spot's cone plausibly reaches the camera frustum, 0 otherwise. Always 1 for non-spot lights so existing omni-only formulas are unaffected", kFormulaParam_LightSpotVisible },
		{ "lightplayerattached", "1 if the light is attached to the player's scene graph (held torch, Candlelight); its shadow sits at the viewer, where artifacts are most visible", kFormulaParam_LightPlayerAttached },
		{ "lightcoverage", "projected screen coverage: (radius/viewZ)^2, clamped when the camera is inside the light (~4 max); 0 when fully behind the camera", kFormulaParam_LightCoverage },
		{ "lightscreenarea", "view-impact 0..1: fraction of the screen the light's influence sphere covers, clamped to the frustum. ~1 for a light filling the view, ~0 for one whose lit volume barely reaches the screen. Correctly counts lights behind the camera whose light (and shadows) still reach the visible scene -- prefer this over lightcoverage", kFormulaParam_LightScreenArea },
		{ "lightlum", "Rec.709 luminance of the diffuse color x fade, as rendered: 4x the engine fade for inverse-square lights", kFormulaParam_LightLum },
		{ "lightattcam", "Skyrim falloff attenuation (1-(d/r)^2)^2 at the camera; 0 outside the radius", kFormulaParam_LightAttCam },
		{ "lightattplayer", "Skyrim falloff attenuation (1-(d/r)^2)^2 at the player; 1 for a carried light", kFormulaParam_LightAttPlayer },
		{ "lightdynamiccasters", "live dynamic-caster presence for this light: skinned (actor/creature) casters in its geometry list, +1 when the player stands inside the radius, or 1 if a recent accumulate saw a mover; 0 for purely static content", kFormulaParam_LightDynamicCasters },
		{ "camerax", "camera world X", kFormulaParam_CameraX },
		{ "cameray", "camera world Y", kFormulaParam_CameraY },
		{ "cameraz", "camera world Z", kFormulaParam_CameraZ },
		{ "isinterior", "1 in interior cells, 0 outdoors", kFormulaParam_IsInterior },
		{ "timeofday", "in-game hour (0.0-24.0)", kFormulaParam_TimeOfDay },
		{ "frametime", "EMA-smoothed frame time (ms)", kFormulaParam_FrameTime },
		{ "frametarget", "90th-percentile recent frame time (ms) -- headroom ceiling", kFormulaParam_FrameTarget },
		{ "stableframes", "consecutive frames EMA has been below frametarget", kFormulaParam_StableFrames },
	};

	/// True if the node's scene-graph ancestry reaches the player's 3D
	/// (either person): held torches and Candlelight-style spell lights.
	bool IsPlayerAttached(const RE::NiAVObject* node);

	/// Where a flickering light rests: the engine and Light Placer move it inside its parent node every frame, so the parent's
	/// position; the live position for any other light.
	RE::NiPoint3 RestOrigin(RE::NiLight* ni);

	/// True when `node` is `root0` or `root1` or hangs under one of them; false past 64 parents or on a chain freed mid-walk.
	bool HangsUnder(const RE::NiAVObject* node, const RE::NiAVObject* root0, const RE::NiAVObject* root1 = nullptr) noexcept;

	/// The actor whose 3D holds this object, or null; safe while the scene tears down.
	RE::Actor* CarrierOf(const RE::NiAVObject* ni) noexcept;

	/// Geometric + photometric per-light signals computed once per candidate.
	struct LightGeometry
	{
		float lum = 0.0f;         ///< Rec.709 luminance of diffuse x fade
		float coverage = 0.0f;    ///< Projected solid-angle proxy; 0 behind camera
		float attCam = 0.0f;      ///< Skyrim falloff attenuation at camera
		float attPlr = 0.0f;      ///< Skyrim falloff attenuation at player
		float sizeProxy = 0.0f;   ///< Classifier input: max(sqrt(coverage), att)
		float screenArea = 0.0f;  ///< Viewport-clamped projected sphere area [0,1]
	};
	LightGeometry ComputeLightGeometry(const RE::BSShadowLight* light, const RE::NiCamera* camera, float lightRadius);

	/// Drops the EMA position anchor ComputeLightGeometry keeps for `ni`. Call when a pool slot
	/// acquires a light pointer (fresh or recycled address) so a stale anchor from the previous
	/// occupant can't poison the newcomer's score for ~25 frames.
	void ResetScoreAnchor(const RE::NiLight* ni);

	/// Sets camera/scene formula params once per scheduler frame.
	void SetupSceneFormula(const RE::NiCamera* camera);

	/// Sets per-light formula params for a candidate light.
	void SetupLightFormula(const RE::BSShadowLight* light, const RE::NiCamera* camera, int32_t index);

	/// Evaluates s_formulaScore for a light.
	double CalculateLightScore(const RE::BSShadowLight* light, const RE::NiCamera* camera, int32_t index, float* outImpact = nullptr);

	/// True if NiLight was promoted normal to shadow.
	bool IsPromotedLight(RE::NiLight* ni);

	// ---------------------------------------------------------------------
	// Budget module (ShadowBudget.cpp)
	// ---------------------------------------------------------------------

	/// 90th-percentile of recent frame-time ring.
	float ComputeFrameTimePercentile90();

	// ---------------------------------------------------------------------
	// Slot allocator module (ShadowSlotAllocator.cpp)
	// ---------------------------------------------------------------------

	extern std::int32_t s_initialShadowMapResolution;

	/// VRAM allocation verdict vs DXGI budget limits.
	struct VRAMVerdict
	{
		bool tight = false;
		bool over = false;
		ImVec4 colour{ 0.55f, 0.85f, 0.55f, 1 };
	};
	VRAMVerdict EvaluateVRAMVerdict(std::uint64_t shadowBytes, std::uint64_t freeBytes, std::uint64_t budgetBytes);

	/// Verifies actual kSHADOWMAPS slice count against requested count.
	void RefreshInstalledSlotCount();

	/// Reads kSHADOWMAPS underlying Texture2D descriptor.
	bool TryReadShadowTextureDesc(D3D11_TEXTURE2D_DESC& out);

	// ---------------------------------------------------------------------
	// Caster classifier module (ShadowCasterClassifier.cpp)
	// ---------------------------------------------------------------------

	// Contribution-culling diagnostics, defined in ShadowCasterClassifier.cpp;
	// exchanged/read by ScheduleShadowCasters for Tracy plots and the snapshot.
	extern std::atomic<uint32_t> s_casterCullCount;
	extern std::atomic<uint64_t> s_cullPoolDropTotal;
	extern std::atomic<uint64_t> s_casterCullTotal;
	extern std::atomic<uint32_t> s_hemisphereReassignCount;
	extern std::atomic<uint64_t> s_hemisphereReassignTotal;
	extern std::atomic<uint32_t> s_hemisphereDropCount;
	extern std::atomic<uint64_t> s_hemisphereDropTotal;
	extern std::atomic<uint64_t> s_passlessCasterSkipTotal;
	extern std::atomic<uint64_t> s_flameHolderSkipTotal;
	/// Indexed by the classifier's PasslessReason (0 unused).
	extern std::atomic<uint64_t> s_passlessCasterSkipByReason[5];
	extern std::atomic<uint32_t> s_frontAppendCount;
	extern std::atomic<uint32_t> s_backOnlyAppendCount;
	extern std::atomic<uint64_t> s_frontAppendTotal;
	extern std::atomic<uint64_t> s_backOnlyAppendTotal;
	extern std::atomic<bool> s_casterCountersEnabled;

	// Accumulate-scoped handoff between EnableLight (writer) and the
	// AppendVirtual cull hooks (reader), set around each light's Accumulate call.
	extern std::atomic<RE::BSShadowLight*> s_currentCullLight;
	extern std::atomic<bool> s_accumRebuildAttach;
	extern std::unordered_set<const RE::BSGeometry*> s_healAttached;

	/// Arms/disarms the accumulate-scoped handoff above, latching the calling
	/// thread as the walk owner. Pass nullptr to disarm.
	void SetCurrentCullLight(RE::BSShadowLight* a_light);

	/// The light this thread is accumulating, or null if the caller is a
	/// foreign thread sharing our hooked vtables (see s_cullThreadId).
	RE::BSShadowLight* CurrentCullLight();

	/// Publishes the sun's cascade cameras so the base cull hook drops casters
	/// that register no shadow-map pass from the sun's collected-list replay.
	void SetSunCullCameras(RE::BSShadowLight* a_sun);

	/// Static/dynamic split-cache caster-pass selector, written by EnableLight
	/// and read by the cull-append hooks.
	enum class CasterPass : int
	{
		All = 0,         ///< keep every caster (normal / measurement)
		StaticOnly = 1,  ///< keep only pose-stable casters (build static cache)
		DynamicOnly = 2  ///< keep only moving casters (composite over cache)
	};
	extern std::atomic<int> s_cullPassMode;

	extern std::atomic<uint32_t> s_staticCasterDraws;
	extern std::atomic<uint32_t> s_dynamicCasterDraws;

	/// Thread running RenderLightGuarded's Render(), or 0; InShadowRenderWindow() is true only on that thread.
	extern std::atomic<uint32_t> s_shadowRenderThreadId;
	/// Guard skips during the current Render() call; non-zero means the light was not fully drawn.
	extern std::atomic<uint32_t> s_passGuardTripsThisRender;
	/// The light being rendered, for the guard's one-shot diagnostic log.
	extern std::atomic<RE::BSShadowLight*> s_renderingLight;
	extern std::atomic<uint64_t> s_passGuardChecksTotal;
	extern std::atomic<uint64_t> s_passGuardCycleSkipsTotal;
	extern std::atomic<uint64_t> s_passGuardFaultSkipsTotal;
	extern std::atomic<uint64_t> s_passGuardCapExceededTotal;
	extern std::atomic<uint64_t> s_passGuardCycleRepairsTotal;

	/// Why RenderScheduledShadowLights returned without rendering the lights accumulated that frame.
	enum class RenderSkipReason : size_t
	{
		SessionReset,
		PortalTransition,
		TeardownWaiting,
		TeardownRace,
	};
	inline constexpr size_t kRenderSkipReasonCount = 4;
	static_assert(static_cast<size_t>(RenderSkipReason::TeardownRace) + 1 == kRenderSkipReasonCount);
	extern std::atomic<uint64_t> s_renderSkipByReason[kRenderSkipReasonCount];
	void NoteRenderSkipped(RenderSkipReason a_reason);

	/// Lights that were accumulated and then not rendered.
	extern std::atomic<uint64_t> s_staleAccumulateTotal;
	/// Stale lights that were accumulated in a frame whose render exited early.
	extern std::atomic<uint64_t> s_staleAfterRenderSkipTotal;
	extern std::atomic<uint64_t> s_stalePassClearsTotal;
	/// Frame and reason of the most recent early-exit render.
	extern std::atomic<uint32_t> s_lastRenderSkipFrame;
	extern std::atomic<size_t> s_lastRenderSkipReason;

	/// Subsets of the stale, repair and registration-ring counts that involved a promoted (normal->shadow) light.
	extern std::atomic<uint64_t> s_stalePromotedTotal;
	extern std::atomic<uint64_t> s_passGuardRepairsPromotedTotal;
	extern std::atomic<uint64_t> s_passRegRingsPromotedTotal;
	/// Registrations checked, and those whose pass closed a passGroupNext ring (counted only while the trace is enabled).
	extern std::atomic<uint64_t> s_passRegChecksTotal;
	extern std::atomic<uint64_t> s_passRegRingsTotal;
	/// Hooks BSBatchRenderer::RegisterPass/RegisterPassSorted; inert until the trace is enabled.
	void InstallPassRegistrationHooks();
	/// Protects the engine's queued shadow batches across teardown and cell-grid replacement.
	void InstallEngineShadowSceneHooks();
	/// Disables the engine's focus shadows; their render loop crashes on unallocated accumulators.
	void SuppressEngineFocusShadows();

	/// Unlinks the pass groups a light's accumulators kept from an accumulate that was never rendered, so the
	/// next accumulate does not register recycled passes into them. False if any renderer faulted while clearing.
	bool ClearStaleAccumulatedPasses(RE::BSShadowLight* a_light);

	/// Renders one shadow light with the pass-chain guard armed. False if the guard skipped any of its
	/// passes, in which case the light is not fully drawn and must not be marked rendered.
	bool RenderLightGuarded(RE::BSShadowLight* a_light, uint32_t& a_index);

	// Per-accumulate split-cache visitation state, reset/consumed by EnableLight.
	extern std::uint64_t s_visitStaticHash;
	/// Sphere of the current light that its flicker never shrinks below; a static caster outside it joins s_visitRim instead of the hash.
	extern RE::NiPoint3 s_visitSteadyCenter;
	extern float s_visitSteadyRadius;
	extern std::vector<RimCaster<RE::NiPoint3>> s_visitRim;
	extern std::atomic<uint32_t> s_visitDynamicCount;
	extern std::atomic<uint32_t> s_visitStaticCount;
	/// Classifier epoch the current light's cached bake was taken at.
	extern int s_visitBakeEpoch;
	/// The current walk met a caster whose class changed after that bake, so the bake no longer matches the scene.
	extern bool s_visitBakeStale;
	/// References owning the moving casters the current walk met, so a later redraw can walk only them.
	extern std::vector<RE::FormID> s_visitMoverRefs;
	/// The references already in s_visitMoverRefs.
	extern std::unordered_set<RE::FormID> s_visitMoverSeen;
	/// The current walk met a moving caster that belongs to no reference: that light keeps its full walk.
	extern bool s_visitMoverUnrooted;
	/// The current walk can seed a later movers-only walk (a split light, flat), so it records its movers.
	extern bool s_visitCollectMovers;
	/// True when the engine registers no shadow-map pass for `geom` (an effect, particle or water shader, refraction, alpha
	/// blending, or a distance fade below full), so the caster walk skips it.
	bool CastsNoShadowPass(RE::BSGeometry& geom);

	/// Per-caster movement-history record; classification memoized once per
	/// frame by ClassifyCaster (ShadowCasterClassifier.cpp).
	struct CasterMobility
	{
		int lastEpoch = -1;
		int lastVerifyEpoch = -1;  ///< epoch of last full quantize-and-compare (not skip-stamped)
		int framesSinceMove = 0;
		int promoteBackoff = 1;  ///< multiplies the promote window; grows per oscillation
		float cx = 0.0f, cy = 0.0f, cz = 0.0f, cr = 0.0f;
		/// Cached static-hash contribution (identity + quantized worldBound);
		/// valid while the quantized bound is unchanged, i.e. until "moved".
		uint64_t foldHash = 0;
		bool foldHashValid = false;
		bool dynamic = true;
		bool actorAttached = false;                ///< parented under an actor's skeleton
		int ancestryEpoch = -1;                    ///< epoch of the last parent-chain walk
		int classEpoch = -1;                       ///< epoch its static / dynamic class last changed after its first sighting
		const RE::TESObjectREFR* owner = nullptr;  ///< reference the geometry belongs to; its parts move as one
		RE::FormID ownerId = 0;                    ///< owner's form ID, read when owner was; owner may be freed since
		const RE::NiNode* parent = nullptr;        ///< node the geometry hung under when classified
	};
	// Pruned periodically by ScheduleShadowCasters (ShadowScheduler.cpp).
	extern ankerl::unordered_dense::map<RE::BSGeometry*, CasterMobility> s_casterMobility;
	/// Motion of each reference's casters; the address is a key only, never dereferenced.
	extern ankerl::unordered_dense::map<OwnerMotionKey, ObjectMotion> s_ownerMotion;
	extern int s_casterClassEpoch;

	// Camera position captured at accumulate start (EnableLight, writer); the
	// contribution-cull hooks (reader) measure caster screen size from here.
	extern RE::NiPoint3 s_cullCameraPos;

	// True only across a static-cache bake pass, written by
	// RenderScheduledShadowLights; read via StaticPassRedirectActive() below.
	extern std::atomic<bool> s_staticPassActive;

	/// Services the multi-frame diagnostic recorder (devbench capture
	/// kind=shadowmaps); called once per frame from RenderScheduledShadowLights.
	void ServiceShadowFrameRecord();

	// ---------------------------------------------------------------------
	// Engine hooks module (ShadowEngineHooks.cpp)
	// ---------------------------------------------------------------------

#define ShadowField(light, member) \
	(globals::game::isVR ? (light)->GetVRRuntimeData().member : (light)->GetRuntimeData().member)

	RE::ShadowSceneNode* GetShadowSceneNode();
	RE::NiCamera* GetWorldCamera();

	/// True while interior cell BSPortalGraph is transitionally null.
	bool IsPortalGraphTransitioning();

	bool GetSunBool2();

	/// Recomputes cached shadow-cull distance from settings.
	void CallUpdateShadowDistance(bool a_interior);

	/// Couples shadow-cull distance to light fade-out distance.
	void ApplyShadowToLightFadeMatch();

	uint64_t* GetSunPtr();
	uint32_t* GetAccumLightSlot();
	uint32_t* GetMaskIndex();
	uint32_t* GetShadowMask();
	bool LightContainsCamera(const RE::NiLight* a_niLight, const RE::NiCamera* a_camera);
	uint32_t* GetFrameLightCount();

	// VR-only globals
	bool GetVRDrawShadows();
	bool GetVRAccumFirst();
	float GetVRDRSWidthRatio();
	float GetVRDRSHeightRatio();

	// Engine function wrappers
	void GameEnableLight(RE::ShadowSceneNode* ssn, RE::BSLight* light);
	void GameSetShadowCasterSlot(RE::ShadowSceneNode* ssn, RE::BSLight* light, uint32_t index, uint32_t unk);
	void GameClearPortalVisibility(RE::BSPortalGraphEntry* entry);
	bool GamePortalHasSharedVisibility(RE::BSPortalGraphEntry* a, RE::BSPortalGraphEntry* b);
	void GameClearGeometryList(RE::BSLight* light);
	void GameAttachGeometry(RE::BSLight* light, RE::BSGeometry* geom);
	bool GameLightIsInRange(RE::BSLight* light, const RE::NiBound* bound, RE::NiLight* niLight, float scale);
	void GameApplyLensFlare(RE::BSLight* light);

	/// Culling process for first shadow descriptor of a light.
	RE::BSCullingProcess* GetLightCullingProcess(RE::BSShadowLight* light);

	/// Installs AppendVirtual hook for caster culling.
	void InstallCasterCullHook();

	extern bool s_bootEnabled;
	extern bool s_bootEnabledCaptured;
	extern Util::Settings::BootSnapshot<Settings> s_bootSnapshot;

	// ---------------------------------------------------------------------
	// Shadow atlas module (ShadowAtlas.cpp)
	// ---------------------------------------------------------------------

	extern bool s_bootAtlasEnabled;

	inline constexpr uint32_t kAtlasMaxResolution = 16384;

	/// Slot's atlas tile metadata in texels.
	struct AtlasTileTexels
	{
		uint32_t x = 0;
		uint32_t y = 0;
		uint32_t size = 0;
		uint32_t lastRenderFrame = 0;
		bool contentValid = false;
	};

	/// Cumulative atlas clear path statistics.
	struct AtlasClearStats
	{
		uint32_t swallowed = 0;
		uint32_t passedThrough = 0;
		uint32_t tileClears = 0;
		uint32_t tileReallocs = 0;
		uint32_t ownerInvalidations = 0;
		/// EnsureSlotTile calls that walked down without granting the
		/// requested (or larger) class -- allocator-denied, not budget-capped.
		uint32_t allocDenied = 0;
	};
	AtlasClearStats GetAtlasClearStats();

	/// True when atlas is boot-enabled and resources exist.
	bool AtlasActive();

	/// Atlas eviction veto: true if `light` failed UpdateCamera this frame (still
	/// holds a slot, can't redraw to repair a freed tile) OR the hold set itself is
	/// stale because scoring bailed this frame -- a stale set can't say "not held".
	bool IsEvictionHeld(RE::BSShadowLight* light);

	/// True when the demand oracle confirms nobody currently samples this
	/// light's shadow (fails open: unusable samples never read as absent).
	bool DemandSkipCandidate(const LightEntry& e);

	/// Creates/updates atlas resources per frame.
	void UpdateAtlas();

	ID3D11DepthStencilView* AtlasDSV(bool readOnly);
	ID3D11ShaderResourceView* AtlasSRV();
	uint32_t AtlasDim();
	uint32_t AtlasBaseTile();
	float AtlasOccupancy();
	uint64_t AtlasVRAMBytes();
	uint32_t AtlasSnapResolution(uint32_t requested);
	uint32_t AtlasCapacityCells();
	uint32_t CellsForScale(float scale);
	/// True for one light a frame whose tile is above its class while another light has none: it must then redraw whole.
	bool ClaimSurplusReturn(int32_t poolSlot, float scale);
	/// `a_redrawsWhole`: this draw fills the tile with every caster, so a surplus tile can go back without losing any.
	bool EnsureSlotTile(int32_t poolSlot, float scale, bool a_redrawsWhole);
	/// Last game frame whose dynamic casters reached the sampled tile.
	int32_t GetSampledCasterFrame(int32_t poolSlot);
	void MarkSlotTileRendered(int32_t poolSlot, bool a_swapComplete, int32_t a_casterFrame = -1);

	/// Sampling parameters belonging to the rendered tile depth.
	struct ShadowBakeSnapshot
	{
		DirectX::XMFLOAT4X4 projection{};
		DirectX::XMFLOAT4X4 inverseProjection{};
		float radius = 0.0f;
		float bias = 0.0f;
	};
	bool SlotBakeSnapshotPending(int32_t poolSlot);
	void StoreSlotBakeSnapshot(int32_t poolSlot, const ShadowBakeSnapshot& snap);
	bool LoadSlotBakeSnapshot(int32_t poolSlot, ShadowBakeSnapshot& out);

	void FreeSlotTile(int32_t poolSlot);
	/// Moves a still-valid displaced tile record to a light-free index so its
	/// owner can reclaim the content on re-entry; false when unparkable.
	bool ParkOrphanSlotRecord(int32_t poolSlot);
	void FreeAllTiles();

	bool GetSlotTileTexels(int32_t poolSlot, AtlasTileTexels& out);
	/// True when the slot's rendered tile already covers `scale`'s class, so a redraw
	/// would refill the same rect: a staged promotion is not a fit.
	bool SlotTileFits(int32_t poolSlot, float scale);
	int32_t FindFreeSlotByOwner(const void* a_owner);
	/// True when this owner's depth can be sampled, including a tile awaiting reassignment.
	bool HasSampledShadowForOwner(const void* a_owner);
	void DumpSlotTileRegion(int32_t poolSlot, uint32_t a_stamp);

	/// Slot's tile shader UV transform.
	struct AtlasRectUV
	{
		float scaleX = 0.0f;
		float scaleY = 0.0f;
		float biasX = 0.0f;
		float biasY = 0.0f;
		float classScale = 1.0f;
	};
	bool GetSlotAtlasRectUV(int32_t poolSlot, AtlasRectUV& out);

	/// Clears slot tile to far depth.
	void ClearSlotTile(int32_t poolSlot);

	/// Marks the sampled tile's content invalid so the scheduler redraws it. No-op while a
	/// staged promotion exists, because the sampled tile is then not the one being rendered.
	void InvalidateSlotTileContent(int32_t poolSlot);

	// --- Static/dynamic split cache (parallel static depth atlas) ------------

	/// True when parallel static-cache atlas resources are ready.
	bool StaticAtlasReady();

	/// Depth-stencil view for parallel static-cache atlas.
	ID3D11DepthStencilView* StaticAtlasDSV(bool readOnly);

	/// True across static-cache bake pass.
	bool StaticPassRedirectActive();

	/// Clears slot static-cache tile to far depth.
	void ClearStaticSlotTile(int32_t poolSlot);

	/// Copies slot's static tile into live atlas tile, multiplying baked depth by
	/// depthScale (bake radius / live radius) so it stays valid under radius flicker.
	void CopyStaticTileToLive(int32_t poolSlot, float depthScale);

	/// Readies the shaders and buffers WarpStaticTileToLive needs for the slot's tile. False when one cannot be made.
	bool PrepareStaticWarp(int32_t poolSlot);

	/// Reprojects the slot's static tile (baked at the pose given by invBake, normalised by
	/// bakeRadius) onto the light's current pose (liveProj, liveRadius) and writes it into the
	/// live tile. isOmni: 2 = dual paraboloid, 1 = hemisphere. Returns false when unavailable.
	bool WarpStaticTileToLive(int32_t poolSlot, const float* invBake, const float* liveProj, float bakeRadius, float liveRadius, uint32_t isOmni);

	/// Reads slot's static-cache bookkeeping. emptyOut, if non-null, reports whether
	/// the baked tile captured zero casters (a blank bake latched valid).
	bool GetSlotStaticState(int32_t poolSlot, uint64_t& hashOut, bool& validOut, bool* emptyOut = nullptr);

	/// True while a nonempty static bake awaits a completed live composite.
	bool SlotStaticCompositePending(int32_t poolSlot);

	/// Marks slot static tile baked with static-caster hash; a_sawCasters=false records a blank bake.
	void MarkSlotStaticRendered(int32_t poolSlot, uint64_t staticHash, bool a_sawCasters);

	/// Drops one slot's static cache after a bake that did not complete, leaving its live tile and ownership.
	void InvalidateSlotStaticBake(int32_t poolSlot);

	/// Drops every occupied slot's static cache (not the live tile or ownership) --
	/// cell-grid-shift response, see s_pendingCellReset.
	void InvalidateAllStaticBakes();

	// ---------------------------------------------------------------------
	// Scheduler module entry points
	// ---------------------------------------------------------------------

	/// Replaces engine's CalculateActiveShadowCasterLights.
	void ScheduleShadowCasters();

	/// Replaces RenderActiveShadowCasterLights.
	void RenderScheduledShadowLights();

	/// Deactivates a shadow light.
	void DisableLight(RE::BSShadowLight* light);

	/// Demotes a shadow light to normal non-shadow light.
	void ConvertLight(RE::BSShadowLight* light, RE::ShadowSceneNode* ssn, bool isNS);

	/// Human-readable reason a light was converted.
	const char* ConvertReasonText(uintptr_t a_key);

	// ---------------------------------------------------------------------
	// Shared slot/viz state
	// ---------------------------------------------------------------------

	inline constexpr const char* kShadowTypeNames[] = { "Spot", "Hemisphere", "Omni" };

	extern std::vector<ShadowSlotInfo> s_shadowSlotInfos;
	extern uint32_t s_shadowSlotUsage;
	extern std::unordered_map<uintptr_t, ShadowSlotInfo> s_knownLights;
	extern bool s_shadowResolutionDirty;
	extern bool s_shadowDistanceDirty;

	/// Re-applies engine cached shadow-distance values after slider edit.
	void RefreshEngineShadowDistanceCache();

	/// Setting lookup in Display INI pref collection.
	RE::Setting* GetDisplaySetting(const char* a_name);
}
