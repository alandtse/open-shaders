// ShadowScheduler.cpp
// The shadow caster scheduling core: geometry hashing, light transitions, ScheduleShadowCasters, and render dispatch.

#include <bit>
#include <cassert>
#include <cmath>

#include "../../Deferred.h"
#include "../../EngineFixes/AlphaGeometryGroupCeilingFix.h"
#include "../../EngineFixes/CullPoolExhaustionFix.h"
#include "../../Globals.h"
#include "../../GpuPass.h"
#include "../../Hooks.h"
#include "../../State.h"
#include "../../Utils/Game.h"
#include "../../Utils/PerfUtils.h"
#include "../../Utils/UI.h"
#include "../../Utils/WorldCamera.h"
#include "../LightLimitFix.h"
#include "../Upscaling.h"
#include "../VR.h"
#include "Common.h"
#include "I18n/I18n.h"
#include "LitCap.h"
#include "LitRegion.h"
#include "ShadowCasterInternal.h"
#include "ShadowMeshExclusions.h"
#include "SplitLatchBackoff.h"
#include "Utils/Game.h"

#include <Windows.h>  // SEH (__try) for the shadow-light usability backstop

#define I18N_KEY_PREFIX "feature.light_limit_fix."

namespace ShadowCasterManager
{
	// Shadow map content hash for cached-shadow-map detection.

	/// EMA-anchored per-light radius, shared by the redraw and static-cache
	/// hashes so flicker-jitter alone can't defeat either.
	static std::unordered_map<const RE::NiLight*, float> s_hashRadiusAnchor;

	static float FlickerIntensityAmplitude(RE::NiLight* ni);

	static float AnchoredRadiusForHash(RE::NiLight* ni, float liveRadius)
	{
		PruneIfOversized(s_hashRadiusAnchor, 1024);
		auto [it, isNew] = s_hashRadiusAnchor.try_emplace(ni, liveRadius);
		if (isNew)
			return it->second;
		if (const float amplitude = FlickerIntensityAmplitude(ni); amplitude > 0.0f)
			it->second = HeldFlickerRadius(it->second, liveRadius, FlickerRadiusBand(amplitude));
		else
			it->second += 0.15f * (liveRadius - it->second);
		return it->second;
	}

	// SEH in their own functions: GetUserData and NiAVObject::parent walk pointers that are not refcounted and can dangle during
	// scene teardown.
	static RE::TESObjectLIGH* OwnerLight(const RE::NiLight* ni) noexcept
	{
		__try {
			auto* ref = ni->GetUserData();
			auto* base = ref ? ref->GetObjectReference() : nullptr;
			return base ? base->As<RE::TESObjectLIGH>() : nullptr;
		} __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
		}
		return nullptr;
	}

	static bool ParentTranslate(const RE::NiAVObject* ni, RE::NiPoint3& out) noexcept
	{
		__try {
			if (const auto* parent = ni->parent) {
				out = parent->world.translate;
				return true;
			}
		} __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
		}
		return false;
	}

	struct FlickerAmplitudes
	{
		float movement = 0.0f;
		float intensity = 0.0f;
	};

	/// Movement and intensity amplitudes of the flickering Light record a light was made from (its owner's when none is known), 0 when
	/// it does not flicker; cached per NiLight and Light record, so a light made at a freed light's address is read again.
	static FlickerAmplitudes FlickerOf(RE::NiLight* ni)
	{
		static std::unordered_map<const RE::NiLight*, std::pair<RE::FormID, FlickerAmplitudes>> s_flickerAmplitudes;
		PruneIfOversized(s_flickerAmplitudes, 1024);
		const auto formId = LLFCommon::RuntimeLightDataExt::Get(ni)->lighFormId;
		auto [it, isNew] = s_flickerAmplitudes.try_emplace(ni, formId, FlickerAmplitudes{});
		bool refresh = isNew || it->second.first != formId;
		if (!refresh && !formId) {
			// A light without a Light record may gain an owner later, so re-read it once per frame, not per call.
			static PerFrameCache<const RE::NiLight*, bool> s_ownerReadThisFrame;
			s_ownerReadThisFrame.Get(static_cast<uint32_t>(*globals::game::frameCounter), ni, [&refresh] { return refresh = true; });
		}
		if (refresh) {
			const RE::TESObjectLIGH* ligh = formId ? RE::TESForm::LookupByID<RE::TESObjectLIGH>(formId) : nullptr;
			if (!ligh)
				ligh = OwnerLight(ni);
			it->second = { formId, ligh && !ligh->GetNoFlicker() ?
									   FlickerAmplitudes{ ligh->data.flickerMovementAmplitude, ligh->data.flickerIntensityAmplitude } :
									   FlickerAmplitudes{} };
		}
		return it->second.second;
	}

	static float FlickerMovementAmplitude(RE::NiLight* ni)
	{
		return FlickerOf(ni).movement;
	}

	/// Intensity amplitude of an inverse-square light's flickering Light record, the only kind whose radius follows its fade; 0
	/// for any other light.
	static float FlickerIntensityAmplitude(RE::NiLight* ni, const FlickerAmplitudes& a_flicker)
	{
		return LLFCommon::RuntimeLightDataExt::Get(ni)->flags.any(LightLimitFix::LightFlags::InverseSquare) ? a_flicker.intensity : 0.0f;
	}

	static float FlickerIntensityAmplitude(RE::NiLight* ni)
	{
		return FlickerIntensityAmplitude(ni, FlickerOf(ni));
	}

	/// Where a flickering light rests: the engine and Light Placer move it inside its parent node every frame, so the parent's
	/// position; the live position for any other light.
	static RE::NiPoint3 RestOrigin(RE::NiLight* ni)
	{
		static PerFrameCache<const RE::NiLight*, std::optional<RE::NiPoint3>> rests;
		const auto& rest = rests.Get(static_cast<uint32_t>(*globals::game::frameCounter), ni, [ni]() -> std::optional<RE::NiPoint3> {
			const auto& local = ni->local.translate;
			RE::NiPoint3 parent;
			if (WithinFlickerReach(local.x, local.y, local.z, FlickerMovementAmplitude(ni)) && ParentTranslate(ni, parent))
				return parent;
			return std::nullopt;
		});
		return rest.value_or(ni->world.translate);
	}

	/// True in the Pinned flicker mode, which the menu offers only while cached shadows are kept across flicker.
	static bool ShadowsFromRest()
	{
		return TolerantSplit() && GetFlickerMode() == static_cast<int>(FlickerShadowModeEnum::Pinned);
	}

	/// How far flicker moves the point a light's shadow is drawn from: nowhere in the pinned flicker mode.
	static float ShadowMovementAmplitude(RE::NiLight* ni)
	{
		return ShadowsFromRest() ? 0.0f : FlickerMovementAmplitude(ni);
	}

	/// Where a light's shadow is drawn from: the rest position in the pinned flicker mode, so a fixture's shadow holds still while
	/// the light flickers; the live position otherwise, which the warped mode reprojects the cached shadow to.
	static RE::NiPoint3 ShadowOrigin(RE::NiLight* ni)
	{
		return ShadowsFromRest() ? RestOrigin(ni) : ni->world.translate;
	}

	/// True when the static half of a split shadow is judged at the light's rest spot: the warped flicker mode reprojects a
	/// paraboloid bake to the live flame, so a flicker swing must not rebake it.
	static bool StaticFromRest(RE::BSShadowLight* light)
	{
		return TolerantSplit() && GetFlickerMode() == static_cast<int>(FlickerShadowModeEnum::Warped) && light->GetIsParabolicLight();
	}

	/// True for a light whose flicker moves it while Warped reprojects only a paraboloid's cached depth: its cached tile would stay at
	/// the bake spot, so it renders full.
	static bool FlickerUnwarped(RE::BSShadowLight* light)
	{
		auto* ni = light->light.get();
		return ni && TolerantSplit() && GetFlickerMode() == static_cast<int>(FlickerShadowModeEnum::Warped) && !light->GetIsParabolicLight() &&
		       FlickerMovementAmplitude(ni) > 0.0f;
	}

	/// Shared by the redraw hash and static-cache hash so both quantize a move
	/// the same way; each passes the origin it judges from.
	static std::uint64_t FoldLightPose(std::uint64_t h, RE::NiLight* ni, float posStep, const RE::NiPoint3& origin)
	{
		const float kPosStep = std::max(posStep, 1.0f);
		constexpr float kRotStep = 0.01f;
		constexpr float kRadiusStep = 1.0f;

		const auto& t = origin;
		h = HashCombineFloat(h, QuantizeFloat(t.x, kPosStep));
		h = HashCombineFloat(h, QuantizeFloat(t.y, kPosStep));
		h = HashCombineFloat(h, QuantizeFloat(t.z, kPosStep));
		// Spot direction lives in the rotation matrix, so this covers a spot
		// re-aiming without translating.
		const auto& r = ni->world.rotate;
		for (int i = 0; i < 3; ++i)
			for (int j = 0; j < 3; ++j)
				h = HashCombineFloat(h, QuantizeFloat(r.entry[i][j], kRotStep));
		// NiPointLight uses .x. Hashed on the EMA anchor, not the live flicker-
		// jittered value -- see AnchoredRadiusForHash above.
		h = HashCombineFloat(h,
			QuantizeFloat(AnchoredRadiusForHash(ni, ni->GetLightRuntimeData().radius.x), kRadiusStep));
		return h;
	}

	/// Calls `fn` on every geometry attached to `light`, in the order the engine keeps them.
	template <class Fn>
	static void ForEachAttachedGeometry(RE::BSShadowLight* light, Fn&& fn)
	{
		// worldBound and skinInstance sit on different cache lines of a geometry
		// that the walk has not touched this frame: pull a few ahead.
		constexpr int kPrefetchAhead = 8;
		auto lookahead = light->geomList.begin();
		const auto listEnd = light->geomList.end();
		for (int i = 0; i < kPrefetchAhead && lookahead != listEnd; ++i)
			++lookahead;
		for (auto& nip : light->geomList) {
			if (lookahead != listEnd) {
				if (const auto* ahead = (*lookahead).get()) {
					_mm_prefetch(reinterpret_cast<const char*>(&ahead->worldBound), _MM_HINT_T0);
					_mm_prefetch(reinterpret_cast<const char*>(&ahead->GetGeometryRuntimeData().skinInstance), _MM_HINT_T0);
				}
				++lookahead;
			}
			if (auto* ts = nip.get())
				fn(ts);
		}
	}

	/// Folds a caster's identity into `h`.
	static std::uint64_t FoldCasterId(std::uint64_t h, const RE::BSGeometry* ts)
	{
		const auto raw = reinterpret_cast<std::uintptr_t>(ts);
		h = HashCombine(h, static_cast<std::uint32_t>(raw));
		return HashCombine(h, static_cast<std::uint32_t>(raw >> 32));
	}

	/// Folds a caster's identity and its worldBound (centre on `posStep`, radius on whole units) into `h`.
	static std::uint64_t FoldCaster(std::uint64_t h, const RE::BSGeometry* ts, float posStep)
	{
		constexpr float kRadiusStep = 1.0f;
		h = FoldCasterId(h, ts);
		const auto& wb = ts->worldBound;
		h = HashCombineFloat(h, QuantizeFloat(wb.center.x, posStep));
		h = HashCombineFloat(h, QuantizeFloat(wb.center.y, posStep));
		h = HashCombineFloat(h, QuantizeFloat(wb.center.z, posStep));
		h = HashCombineFloat(h, QuantizeFloat(wb.radius, kRadiusStep));
		return h;
	}

	/// Hash of a shadow map's content-determining inputs (light pose+radius,
	/// each caster's worldBound+identity); unchanged hash means the cached slot is current.
	/// Also counts skinned casters on the same walk: pose animation never
	/// moves worldBound, so the hash alone cannot see them.
	static std::uint64_t ComputeShadowGeomHash(RE::BSShadowLight* light, float posStep, uint32_t& skinnedOut)
	{
		skinnedOut = 0;
		if (!light)
			return 0;
		auto* ni = light->light.get();
		if (!ni)
			return 0;
		std::uint64_t h = 0x9e3779b97f4a7c15ull;  // arbitrary nonzero seed
		// Coarse radius fold: a permanent radius change must retire the baked
		// depth + snapshot. Truncated (not quantized-with-hysteresis) and anchored
		// like FoldLightPose's radius fold, so flicker alone can't flip it.
		h = h * 31 + static_cast<std::uint64_t>(
						 AnchoredRadiusForHash(ni, ni->GetLightRuntimeData().radius.x) / 64.0f);

		h = FoldLightPose(h, ni, posStep, ShadowOrigin(ni));

		// Caster set + each caster's worldBound (engine-updated). Same steps
		// the pose fold uses, so caster motion and light motion agree on what
		// counts as "moved".
		const float kPosStep = std::max(posStep, 1.0f);
		ForEachAttachedGeometry(light, [&](const RE::BSGeometry* ts) {
			if (ts->GetGeometryRuntimeData().skinInstance)
				skinnedOut++;
			h = FoldCaster(h, ts, kPosStep);
		});

		return h;
	}

	/// Player body height: a spot's frustum test uses the player's feet, so the beam
	/// counts as reaching the player when it passes within this distance of them.
	constexpr float kPlayerCasterReachUnits = 128.0f;

	/// True when a body standing at `pp` is inside `light`'s radius, or for a spot inside its
	/// lit frustum (a spot's radius can span the whole cell). O(1), safe every frame.
	static bool WithinLightRadius(RE::BSShadowLight* light, const RE::NiPoint3& pp, float reachPad = 0.0f)
	{
		const auto* ni = light ? light->light.get() : nullptr;
		if (!ni)
			return false;
		const float r = ni->GetLightRuntimeData().radius.x + reachPad;
		if (ni->world.translate.GetSquaredDistance(pp) >= r * r)
			return false;
		if (!light->GetIsFrustumLight() || !s_settings.SpotLitRegion)
			return true;
		float proj[16], inv[16];
		if (!GetLightProjection(light, proj, inv))
			return true;
		const float bodyPos[3] = { pp.x, pp.y, pp.z };
		const float beamDistance = LightLimitFixLitRegion::DistanceToFrustum(proj, bodyPos);
		return beamDistance < kPlayerCasterReachUnits + reachPad;
	}

	/// True when the player stands within `light`'s reach. Player-specific supplement to the
	/// geomList-derived signals: the player's geometry usually isn't in geomList at scheduling time.
	static bool PlayerWithinLightRadius(RE::BSShadowLight* light, float reachPad = 0.0f)
	{
		auto* plr = globals::game::player;
		return plr && WithinLightRadius(light, plr->GetPosition(), reachPad);
	}

	/// True when a light reaches the player's body, so its shadow on them must not drop out.
	static bool ShadowsPlayer(RE::BSShadowLight* light)
	{
		return s_settings.ProtectPlayerShadows && PlayerWithinLightRadius(light, kPlayerCasterReachUnits);
	}

	RE::Actor* CarrierOf(const RE::NiAVObject* ni) noexcept
	{
		return OwnerAs<RE::Actor>(ni);
	}

	/// The body a dynamic omni light is carried by, or null: the first-person model while the player carrying it is seen in first person.
	/// Looked up once per light per frame and held until the next frame, so the culling jobs never see it freed mid-frame.
	static const RE::NiAVObject* CarrierBody(RE::BSShadowLight* light)
	{
		static PerFrameCache<RE::BSShadowLight*, RE::NiPointer<RE::NiAVObject>> bodies;
		return bodies.Get(static_cast<uint32_t>(*globals::game::frameCounter), light, [light]() -> RE::NiPointer<RE::NiAVObject> {
						 auto* ni = light->light.get();
						 auto* carrier = ni && light->dynamic && light->GetIsOmniLight() ? CarrierOf(ni) : nullptr;
						 if (!carrier)
							 return nullptr;
						 const auto* camera = globals::game::playerCamera;
						 return RE::NiPointer<RE::NiAVObject>(carrier->Get3D(carrier == globals::game::player && camera && camera->IsInFirstPerson()));
					 })
		    .get();
	}

	/// Flags the draws of a carried light's shadow so the paraboloid pass drops the casters hugging it, its holder's hand among them.
	class CarriedShadowScope
	{
	public:
		explicit CarriedShadowScope(bool a_carried) :
			state(a_carried ? globals::state : nullptr),
			wasSet(state && (state->permutationData.ExtraShaderDescriptor & kCarried) != 0)
		{
			if (state)
				state->permutationData.ExtraShaderDescriptor |= kCarried;
		}
		~CarriedShadowScope()
		{
			if (state && !wasSet)
				state->permutationData.ExtraShaderDescriptor &= ~kCarried;
		}
		CarriedShadowScope(const CarriedShadowScope&) = delete;
		CarriedShadowScope& operator=(const CarriedShadowScope&) = delete;

	private:
		static constexpr uint32_t kCarried = static_cast<uint32_t>(State::ExtraShaderDescriptors::CarriedShadowLight);
		State* state;
		bool wasSet;
	};

	/// Keep the seam off the carrier when UpdateCamera sets both cameras and EnableLight refreshes the front one.
	template <class F>
	static decltype(auto) WithCarrierFacing(RE::BSShadowLight* light, const RE::NiAVObject* body, F&& apply)
	{
		auto* ni = light->light.get();
		const auto origin = ni ? ShadowOrigin(ni) : RE::NiPoint3{};
		if (!body && (!ni || origin == ni->world.translate))
			return apply();
		const SKSE::stl::scope_exit restorePose([ni, rotate = ni->world.rotate, translate = ni->world.translate] {
			ni->world.rotate = rotate;
			ni->world.translate = translate;
		});
		ni->world.translate = origin;
		if (body) {
			const auto toBody = body->worldBound.center - origin;
			FacingRotation(toBody.x, toBody.y, toBody.z, ni->world.rotate.entry);
		}
		return apply();
	}

	/// Player-only dynamic-caster proxy, applied every frame on top of the
	/// (possibly stale) cached geomList hash -- see ComputeShadowGeomHash's
	/// walk cache below. Must never be folded into the cached hash itself: a
	/// stationary light the player walks through would then hash constant for
	/// up to kGeomHashRehashInterval frames, freezing their shadow and, with
	/// RedrawDueGateEnabled, starving its redraw admission -- reads as flicker
	/// (the actual reported bug this fixes). All actors would starve the
	/// budget, so this stays player-only; O(1), safe to run uncached.
	static std::uint64_t FoldPlayerCasterProxy(std::uint64_t h, RE::BSShadowLight* light, float posStep)
	{
		if (!PlayerWithinLightRadius(light))
			return h;
		const auto pp = globals::game::player->GetPosition();
		const float actorStep = std::clamp(posStep, 1.0f, 8.0f);
		h = HashCombineFloat(h, QuantizeFloat(pp.x, actorStep));
		h = HashCombineFloat(h, QuantizeFloat(pp.y, actorStep));
		h = HashCombineFloat(h, QuantizeFloat(pp.z, actorStep));
		return h;
	}

	/// A carried light's camera faces its carrier's body, which the node's own pose does not see turn; folded every frame, uncached.
	static std::uint64_t FoldCarrierAim(std::uint64_t h, RE::BSShadowLight* light, float posStep)
	{
		const auto* body = CarrierBody(light);
		if (!body)
			return h;
		const float aimStep = std::max(posStep, 1.0f);
		h = HashCombineFloat(h, QuantizeFloat(body->worldBound.center.x, aimStep));
		h = HashCombineFloat(h, QuantizeFloat(body->worldBound.center.y, aimStep));
		h = HashCombineFloat(h, QuantizeFloat(body->worldBound.center.z, aimStep));
		return h;
	}

	/// Frame of a light's most recent UpdateCamera pass (exit hysteresis, keyed by
	/// recency not a resettable counter); valid for kCameraExitStreak frames even
	/// for a never-yet-slotted candidate.
	std::unordered_map<RE::BSShadowLight*, int32_t> s_lastValidFrame;

	/// Lights that have already rendered shadow content once. Keyed by NiLight,
	/// like the atlas slot owner: it outlives both pool churn and the wrapper
	/// recreation a promotion does, which is exactly what the fade-in must not
	/// restart on. Cleared on the scene/cell resets that recycle NiLights.
	std::unordered_set<const RE::NiLight*> s_everHadShadow;

	/// Lights whose shadow had faded out before they lost their slot, so a reclaimed tile fades back in rather than popping in.
	std::unordered_set<const RE::NiLight*> s_fadedOutLights;

	// UpdateCamera's inputs are flicker-jittered every frame, so a light near
	// the sphere-vs-frustum boundary flaps at flicker frequency without this.
	constexpr uint32_t kCameraExitStreak = 60;

	/// Consecutive-desire frames before a light may grow into a larger tile class.
	/// Leaky and geometry-only, so unrelated pool churn no longer resets it.
	constexpr uint16_t kPromoteStreakFrames = 60;

	/// Lights held this frame (UpdateCamera failed, exit streak immature, but
	/// already held a slot). Excluded from `pending` before budget accounting.
	/// Main::Draw thread only (both populating hooks run on it) -- no lock needed.
	std::unordered_set<RE::BSShadowLight*> s_cameraHold;

	/// Bumped once per non-reentrant ScheduleShadowCasters attempt, before any of
	/// its early returns. s_cameraHoldGeneration only catches up once the hold set
	/// actually finishes repopulating -- see ValidateCandidates. A mismatch means a
	/// bail skipped scoring this frame, so the set is stale, not just possibly empty.
	uint64_t s_scheduleGeneration = 0;
	uint64_t s_cameraHoldGeneration = static_cast<uint64_t>(-1);

	/// Eviction veto: true if the light is genuinely held, OR the hold set is stale
	/// (scoring bailed this frame) -- a stale set can't be trusted to say "not held".
	bool IsEvictionHeld(RE::BSShadowLight* light)
	{
		if (s_cameraHoldGeneration != s_scheduleGeneration)
			return true;
		return light && s_cameraHold.count(light) > 0;
	}

	/// Consecutive frames a light scored below ShadowImpactFloor (exit hysteresis
	/// mirroring s_lastValidFrame); without it a light hovering near the floor
	/// re-bakes every dip and can latch splitExcluded into permanent full renders.
	std::unordered_map<RE::BSShadowLight*, uint32_t> s_belowFloorStreak;

	// CPU-only meters (steady_clock). The budget tracker's per-light cost is a
	// GPU timestamp interval; these answer the walk-vs-submission CPU question
	// it cannot. Accum = the engine Accumulate (cull walk + appends);
	// Submit = Render() (pass setup + draw submission).
	std::atomic<uint64_t> s_cpuAccumUs{ 0 };
	std::atomic<uint64_t> s_cpuSubmitUs{ 0 };
	std::atomic<uint32_t> s_cpuAccumN{ 0 };
	std::atomic<uint32_t> s_cpuSubmitN{ 0 };
	// EnableLight's own cost (setup + accumulate), isolated from Render's
	// GPU-submit cost above -- diagnostic for array-vs-atlas CPU comparisons.
	std::atomic<uint64_t> s_cpuEnableUs{ 0 };
	std::atomic<uint32_t> s_cpuEnableN{ 0 };

	template <class Fn>
	static uint64_t TimeUs(Fn&& fn)
	{
		const auto t0 = std::chrono::steady_clock::now();
		fn();
		return static_cast<uint64_t>(
			std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count());
	}

	/// Kept across ResetSession on purpose: that reset skips the render, and dropping this record
	/// brings pass-group rings back. Keys can dangle, so never dereference them.
	struct AccumulateRecord
	{
		uint32_t frame;
		uint32_t slot;
		RE::NiLight* niLight;
	};
	std::unordered_map<RE::BSShadowLight*, AccumulateRecord> s_lightAccumFrame;
	/// Never pruned from s_lightAccumFrame: the sun does not accumulate indoors, so its stale passes would be forgotten and drawn later.
	static const RE::BSShadowLight* s_accumulatedSun = nullptr;

	static bool IsAccumulateUnrendered(RE::BSShadowLight* light, const AccumulateRecord& accum)
	{
		const auto rendered = s_lightRenderFrame.find(light);
		return rendered == s_lightRenderFrame.end() || rendered->second < accum.frame;
	}

	static void AuditStaleAccumulates()
	{
		static std::unordered_map<RE::BSShadowLight*, uint32_t> s_seen;
		const uint32_t now = globals::state ? globals::state->frameCountAtomic.load(std::memory_order_relaxed) : 0u;
		for (const auto& [light, accum] : s_lightAccumFrame) {
			if (accum.frame >= now)
				continue;
			if (!IsAccumulateUnrendered(light, accum))
				continue;
			auto& seen = s_seen[light];
			if (seen == accum.frame)
				continue;
			seen = accum.frame;
			const bool promoted = IsPromotedLight(accum.niLight);
			const bool demoted = [&] {
				std::shared_lock lock(s_normalConvertMutex);
				return std::any_of(s_normalConvert.begin(), s_normalConvert.end(), [&](const ConvertedLight& c) { return c.light == light; });
			}();
			if (promoted)
				s_stalePromotedTotal.fetch_add(1, std::memory_order_relaxed);
			const bool afterSkippedRender = accum.frame == s_lastRenderSkipFrame.load(std::memory_order_relaxed);
			if (afterSkippedRender)
				s_staleAfterRenderSkipTotal.fetch_add(1, std::memory_order_relaxed);
			if (s_staleAccumulateTotal.fetch_add(1, std::memory_order_relaxed) < 8)
				logger::warn("[SCM] Light {} (promoted={}, demoted={}) was accumulated in frame {} and not rendered by frame {} (afterSkippedRender={}, skipReason={}, slot={}, sessionReset={}, teardownWaiting={})",
					(void*)light, promoted, demoted, accum.frame, now, afterSkippedRender, s_lastRenderSkipReason.load(std::memory_order_relaxed), accum.slot, s_pendingSessionReset.load(std::memory_order_relaxed),
					s_teardownWaiting.load(std::memory_order_relaxed));
		}
		PruneIfOversized(s_seen, 512);
	}

	/// Camera position when the current light's accumulate begins. The contribution
	/// cull measures caster size from here (viewer footprint), not the light.
	RE::NiPoint3 s_cullCameraPos{};

	/// StaticOnly re-bakes issued this frame. A bake re-rasterizes a light's
	/// whole static caster set into its cache tile, so this is the cost the
	/// cache trades against: sustained non-zero means the static set keeps
	/// churning and the cache is paying for itself repeatedly.
	std::atomic<uint32_t> s_staticBakeCount{ 0 };
	/// Cumulative bakes since load, published in the snapshot so a headless A/B
	/// can difference it across a run without attaching a profiler.
	std::atomic<uint64_t> s_staticBakeTotal{ 0 };

	/// Cumulative split-cache accumulates by CasterPass; DynamicOnly over the sum is the cache hit ratio.
	std::atomic<uint64_t> s_splitAccumByMode[3]{};
	/// Cumulative pose refreshes by MoverWalk outcome: the movers alone walked, or why the full walk ran instead.
	std::atomic<uint64_t> s_moverWalkByOutcome[static_cast<size_t>(MoverWalk::kCount)]{};
	/// Cumulative permanent split exclusions by trigger: a pose mismatch against the bake, or the rebake window.
	std::atomic<uint64_t> s_splitLatchMismatchTotal{ 0 };
	std::atomic<uint64_t> s_splitLatchWindowTotal{ 0 };
	std::atomic<uint64_t> s_splitLatchRetryTotal{ 0 };
	/// Bakes retired (latched or dropped on slot reassignment) before any DynamicOnly accumulate reused them.
	std::atomic<uint64_t> s_splitWastedBakeTotal{ 0 };

	/// Tile-class changes that alone made a light dirty: promotions, and the demotions
	/// whose retained tile already held the requested content (the redraws this saves).
	/// Each counts once per scale-change event, not once per frame the change stays pending.
	std::atomic<uint64_t> s_scalePromotionRedraws{ 0 };
	std::atomic<uint64_t> s_scaleDemotionRedrawsAvoided{ 0 };
	/// Promotions the previous `pendingScale > renderedScale` rule dirtied although the
	/// retained tile already held the requested class (the redraws the tile test removes).
	std::atomic<uint64_t> s_scalePromotionRedundantAvoided{ 0 };
	/// Converted-light re-enables run versus skipped because no engine-walk input changed.
	std::atomic<uint64_t> s_convertReEnableRun{ 0 };
	std::atomic<uint64_t> s_convertReEnableToleranceSkipped{ 0 };
	std::atomic<uint64_t> s_convertReEnableSkipped{ 0 };

	/// Cumulative s_pendingCellReset drains since load -- diagnostic for
	/// whether Hook_ResetScene fires only on real zone transitions or also
	/// on ordinary exterior cell-grid streaming during normal movement.
	std::atomic<uint64_t> s_cellResetTotal{ 0 };

	// Each light gets exactly ONE filtered accumulate per frame -- normally
	// DynamicOnly, occasionally StaticOnly to rebake a changed caster set. The
	// atlas slot owns what's actually baked, so a realloc can't leave this stale.
	struct SplitState
	{
		uint64_t pendingHash = 0;    ///< static hash observed on the latest whole-scene accumulate
		bool bakeQueued = true;      ///< a rebake is due -- next accumulate is StaticOnly
		bool bakeThisFrame = false;  ///< this frame's accumulate was StaticOnly (render to cache)
		uint8_t mismatchStreak = 0;  ///< consecutive accumulates whose hash differed from the bake
		/// Casters the bake met past the reach its flicker always holds.
		std::vector<RimCaster<RE::NiPoint3>> bakedRim;
		bool rimDiffers = false;  ///< the latest accumulate met another rim than the bake
		RE::NiPoint3 bakePos{};   ///< light position the static tile was baked at
		RE::NiPoint3 bakeRest{};  ///< rest spot at the bake, judged in place of bakePos while bakeAtRest
		bool bakeAtRest = false;  ///< baked while StaticFromRest held
		bool bakePinned = false;  ///< baked from the rest origin of the Pinned flicker mode
		RE::NiMatrix3 bakeRot{};  ///< light rotation the static tile was baked at
		float bakeRadius = 0.0f;
		float bakeInvProj[16]{};       ///< light-to-world matrix the static tile was baked with
		float bakeProj[16]{};          ///< its inverse, world to light
		RE::NiPoint3 bakeCameraPos{};  ///< where the shadow camera stood for both
		bool bakeInvProjValid = false;
		bool bakePoseValid = false;
		uint8_t poseRebakes = 0;       ///< pose-drift rebakes inside the current window
		uint32_t poseWindowStart = 0;  ///< frame the pose-rebake window opened
		bool splitExcluded = false;    ///< jitter outruns the bake's validity: render full, no split
		uint32_t latchedFrame = 0;     ///< frame splitExcluded was last set
		bool fullThisFrame = false;    ///< this frame's accumulate was All (cap/exclusion fallback)
		/// Retry backoff for the split latch, doubling per retry up to the cap.
		uint32_t latchRetryFrames = SplitLatchBackoff::kInitialRetryFrames;
		/// Last completed accumulate appended >= 1 dynamic caster. Defaults
		/// true (never sleep a light until an accumulate proves it moverless).
		bool sawDynamicLastAccum = true;
		/// The latest StaticOnly bake appended >= 1 static caster. False for a
		/// bake taken before any caster settled: its cache tile is blank.
		bool bakeSawStatic = false;
		/// Baked, and no DynamicOnly accumulate has reused the cache yet.
		bool bakeUnproven = false;
		int bakeEpoch = -1;                      ///< classifier epoch of the latest StaticOnly bake
		bool bakeStale = false;                  ///< a caster changed class since that bake: render full until it is rebaked
		CasterPass accumMode = CasterPass::All;  ///< the split decision of this frame's first accumulate
		std::vector<RE::FormID> moverRefs;       ///< references of the moving casters the last full walk met
		bool moversUnrooted = true;              ///< that walk met a mover with no reference (or none ran yet)
		uint32_t moversFrame = 0;                ///< frame of that walk
		std::uint64_t sceneGeomHash = 0;         ///< ComputeSceneGeomHash when that walk ran
		RE::NiMatrix3 lastRot{};                 ///< light rotation at the previous accumulate
	};
	std::unordered_map<RE::BSShadowLight*, SplitState> s_splitState;

	static void RetireSplitBake(SplitState& st)
	{
		if (st.bakeUnproven) {
			s_splitWastedBakeTotal.fetch_add(1, std::memory_order_relaxed);
			st.bakeUnproven = false;
		}
	}

	// --- Empty-dynamic sleep: schedule-time skip of moverless redraws --------

	// Staleness backstop for sleeping lights: a real redraw at least this
	// often bounds every change the sleep predicate cannot observe (player,
	// off-screen movers, static-set edits) to under a second at 60 fps.
	constexpr int32_t kSleepRedrawIntervalFrames = 45;
	// Slot-phase stagger so lights that fell asleep together (scene load)
	// don't all take their backstop redraw on the same frame.
	constexpr int32_t kSleepStaggerStride = 7;

	// Tile-invalid backoff step and ceiling: an admission that leaves a tile
	// invalid is backed off streak*step frames, capped, instead of
	// re-admitted every frame -- separately clamped to this light's own
	// max-delay ceiling so it can never miss its normal interval.
	constexpr int32_t kTileBackoffStepFrames = 4;
	constexpr int32_t kTileBackoffMaxStreak = 8;

	// Stop-motion reporting floor: ~133ms at 60fps, roughly where a held shadow
	// reads as visible judder. Well inside kSleepRedrawIntervalFrames so a real
	// stall is flagged before the sleep backstop's own redraw masks it.
	constexpr int32_t kStallReportThreshold = 8;

	// Far longer than the sleep backstop: that predicate proves the tile is
	// unchanged, this one only claims nothing samples it, so it's the only
	// bound on a permanent false-negative (a caster thinner than tap pitch).
	constexpr int32_t kZeroDemandRedrawIntervalFrames = 240;

	// Cumulative schedule-time sleep skips since load (snapshot metric).
	std::atomic<uint64_t> s_sleepSkipTotal{ 0 };
	// Cumulative schedule-time zero-demand skips since load (snapshot metric).
	std::atomic<uint64_t> s_demandSkipTotal{ 0 };
	// Cumulative player-protected light-frames, redraws forced past the budget, and slot-cap losses since load.
	std::atomic<uint64_t> s_playerProtectedTotal{ 0 };
	std::atomic<uint64_t> s_playerForcedPastBudgetTotal{ 0 };
	std::atomic<uint64_t> s_playerProtectedExcessTotal{ 0 };

	// Zero-demand-skip audit (measurement only): an oracle cross-checking
	// the engine's frustum cull, plus a counterfactual budget-admission
	// re-run with hard-skipped lights removed.

	// Outside by a tenth of the radius rather than by a texel: the engine's own
	// UpdateCamera runs at a different point in the frame than this read, so a
	// boundary-width disagreement carries no information.
	constexpr float kFrustumAuditMargin = 1.10f;
	// Consecutive frames a light must stay in the suspect quadrant. A moving
	// camera makes any single-frame disagreement meaningless.
	constexpr uint32_t kFrustumAuditStreak = 30;

	/// Consecutive frames a candidate sat in the "engine kept it, sphere is out"
	/// quadrant. Pointer-keyed like s_lastValidFrame; keys are never dereferenced,
	/// so address recycling can only misreport a diagnostic, never a decision.
	std::unordered_map<RE::BSShadowLight*, uint32_t> s_frustumSuspectStreak;

	// Debugging aid: lights already logged once for a "high-priority light is
	// demand-skipped" contradiction, so the warning doesn't repeat every
	// frame. Cleared once the light stops being skip-eligible.
	std::unordered_set<RE::BSShadowLight*> s_highPrioritySkipLogged;

	std::atomic<uint64_t> s_demandSkipEligibleTotal{ 0 };
	std::atomic<uint64_t> s_demandSwapInTotal{ 0 };
	std::atomic<uint64_t> s_demandRedrawsSavedTotal{ 0 };

	int32_t s_demandAuditLastLogFrame = 0;
	constexpr int32_t kDemandAuditLogInterval = 300;

	/// Whether a streak consumer was live last frame. Streaks freeze while none
	/// is, and a frozen count says nothing about the sampling since.
	bool s_demandStreaksActive = false;
	/// Largest lit area among the lights eligible to set the tile cap's reference.
	uint32_t s_litRef = 0;

	/// Audit totals accumulated across the log interval. s_schedDiag resets every
	/// frame, so logging it directly would report one arbitrary sample rather
	/// than a rate.
	struct DemandAuditWindow
	{
		uint64_t frames = 0;
		uint64_t saturatedFrames = 0;
		uint64_t budgetSaturatedFrames = 0;
		uint64_t candidates = 0;
		uint64_t keptOut = 0;
		uint64_t suspects = 0;
		uint64_t slotted = 0;
		uint64_t zero = 0;
		uint64_t subTap = 0;
		uint64_t skipEligible = 0;
		uint64_t swapIn = 0;
		uint64_t swapInAboveEps = 0;
		uint64_t skips = 0;
		int64_t redrawsSaved = 0;
		// Streak-length histograms: bucket i covers [2^(i-1), 2^i - 1], bucket 0
		// is exactly 0. resetHistogram buckets on streak end (misses in-progress
		// streaks); liveSnapshotHistogram recovers those each interval.
		std::array<uint64_t, 9> resetHistogram{};
		std::array<uint64_t, 9> liveSnapshotHistogram{};

		// Stop-motion window, kept separate from the demand-streak histograms: a
		// stall is a scheduler-starvation signal, a demand streak is occlusion
		// duration, and conflating them drowns the former under the latter.
		uint32_t stallMaxOfMax = 0;
		int32_t stallWorstSlot = -1;
		uint64_t stallMaxSum = 0;
		uint64_t stallOver = 0;
		double demandRatioSum = 0.0;
		std::array<uint64_t, 6> stallHistogram{};  // 0, 1-2, 3-7, 8-15, 16-44, 45+
	};
	DemandAuditWindow s_demandAuditWindow;

	static uint32_t EffectiveZeroDemandStreak()
	{
		return kZeroDemandSkipStreak;
	}

	// Mirrors EffectiveZeroDemandStreak() for the producer's tap count, purely
	// for audit-log visibility here -- the actual dispatch reads
	// LightLimitFix::settings directly (LightLimitFix.cpp).
	static uint32_t EffectiveDemandTapCount()
	{
		return LightLimitFix::kDemandTapCount;
	}

	/// True when the published sample supports a per-slot absence verdict. Fails
	/// open on every axis: unmeasured, stale or cluster-saturated frames all
	/// read as "fully visible".
	static bool DemandSampleUsable()
	{
		if (!s_shadowDemand.initialized)
			return false;
		if (s_shadowDemand.frameCounter - s_shadowDemand.lastDrainFrame >= kDemandStaleFrames)
			return false;
		return !s_shadowDemand.clusterSaturated;
	}

	/// Demand array index for a pool entry, or -1 when it has no reading: the
	/// sun's bookkeeping slot and anything past the fixed demand array (which
	/// lands in the producer's overflow counter and always reads 0).
	static int32_t DemandSlotFor(const LightEntry& e)
	{
		if (e.Index < 0 || (s_lights.Sun && e.Index == 0))
			return -1;
		if (static_cast<uint32_t>(e.Index) >= kMaxShadowDemandSlots)
			return -1;
		return e.Index;
	}

	/// Advances each slot's consecutive-samples-below-epsilon streak. Only a
	/// distinct sample counts, so a stalled readback can't re-count one reading
	/// and complete a streak without ever exercising a second jitter offset.
	static void AdvanceDemandStreaks()
	{
		// A streak measured under a different tap pattern is not evidence about
		// this one, so restart every count when the consumers come back on.
		if (!s_demandStreaksActive) {
			s_demandStreaksActive = true;
			for (int i = 0; i < s_lights.Size; i++)
				s_lights.Lights[i].untouchedSamples = 0;
		}
		const bool usable = DemandSampleUsable();
		s_litRef = 0;
		if (usable) {
			for (int i = 0; i < s_lights.Size; i++) {
				const auto& e = s_lights.Lights[i];
				const int32_t slot = e.Light ? DemandSlotFor(e) : -1;
				const auto* ni = e.Light ? e.Light->light.get() : nullptr;
				if (slot >= 0 && ni && LightLimitFixLitCap::SetsReference(s_shadowDemand.litReason[slot], ni->GetLightRuntimeData().radius.x))
					s_litRef = std::max(s_litRef, s_shadowDemand.litSum[slot]);
			}
		}
		for (int i = 0; i < s_lights.Size; i++) {
			auto& e = s_lights.Lights[i];
			// An empty slot's reading belongs to nobody. Zeroing (not skipping) stops
			// a light reclaiming its own free slot from resuming a streak measured
			// before it left -- reclaim is the one acquire path that preserves the entry.
			if (!e.Light) {
				e.untouchedSamples = 0;
				continue;
			}
			if (!usable || e.lastDemandSerial == s_shadowDemand.sampleSerial)
				continue;
			const int32_t slot = DemandSlotFor(e);
			if (slot < 0)
				continue;
			// The demand array is indexed by pool slot, so any divergence between
			// the two attributes one light's visibility to another. Debug-only:
			// GetShadowSlot is a linear scan.
			assert(e.Index == GetShadowSlot(e.Light));
			e.lastDemandSerial = s_shadowDemand.sampleSerial;
			if (LightLimitFixLitCap::IsMeasured(s_shadowDemand.litReason[slot])) {
				e.litSmoothed = LightLimitFixLitCap::Smooth(e.litSmoothed, static_cast<float>(s_shadowDemand.litSum[slot]));
				e.litCapped = LightLimitFixLitCap::NextCapped(e.litCapped, e.litSmoothed, static_cast<float>(s_litRef));
			}
			// Hard reset, not a decay: one above-floor tap is strong evidence of
			// presence (the sparse sampler rarely hits a small lit footprint), so it
			// erases the whole streak. Sampling-gap tolerance lives in streak length.
			if (s_shadowDemand.maxLatest[slot] <= kDemandUntouchedMaxRaw)
				e.untouchedSamples++;
			else {
				// Bucket the completed streak's length before erasing it -- the
				// only point a finished occlusion event's duration is observable.
				s_demandAuditWindow.resetHistogram[DemandStreakBucket(e.untouchedSamples)]++;
				e.untouchedSamples = 0;
			}
		}
	}

	/// Accumulates this frame's audit counters and, on the log cadence, emits a
	/// correctness finding expected near zero (else the oracle is mis-modelled)
	/// and a capacity finding expected large (the normal frustum-vs-visibility gap).
	static void EmitDemandAuditLog(int32_t now)
	{
		auto& w = s_demandAuditWindow;
		w.frames++;
		w.saturatedFrames += s_shadowDemand.clusterSaturated ? 1 : 0;
		w.budgetSaturatedFrames += s_schedDiag.demand_budget_saturated ? 1 : 0;
		w.candidates += static_cast<uint64_t>(s_schedDiag.frustum_audit_candidates);
		w.keptOut += static_cast<uint64_t>(s_schedDiag.frustum_audit_kept_out);
		w.suspects += static_cast<uint64_t>(s_schedDiag.frustum_audit_suspects);
		w.slotted += static_cast<uint64_t>(s_schedDiag.demand_slotted);
		w.zero += static_cast<uint64_t>(s_schedDiag.demand_zero);
		w.subTap += static_cast<uint64_t>(s_schedDiag.demand_sub_tap);
		w.skipEligible += static_cast<uint64_t>(s_schedDiag.demand_skip_eligible);
		w.swapIn += static_cast<uint64_t>(s_schedDiag.demand_swap_in);
		w.swapInAboveEps += static_cast<uint64_t>(s_schedDiag.demand_swap_in_above_eps);
		w.skips += static_cast<uint64_t>(s_schedDiag.demand_skips);
		w.redrawsSaved += s_schedDiag.demand_redraws_saved;

		if (static_cast<uint32_t>(s_schedDiag.stall_max) > w.stallMaxOfMax) {
			w.stallMaxOfMax = static_cast<uint32_t>(s_schedDiag.stall_max);
			w.stallWorstSlot = s_schedDiag.stall_worst_slot;
		}
		w.stallMaxSum += static_cast<uint64_t>(s_schedDiag.stall_max);
		w.stallOver += static_cast<uint64_t>(s_schedDiag.stall_over_threshold);
		w.demandRatioSum += s_schedDiag.demand_ratio;

		if (now - s_demandAuditLastLogFrame < kDemandAuditLogInterval)
			return;
		s_demandAuditLastLogFrame = now;
		const double frames = static_cast<double>(std::max<uint64_t>(w.frames, 1));

		// Snapshot every live entry's CURRENT (possibly in-progress/right-censored)
		// streak once per interval -- the population resetHistogram can't see,
		// since an occlusion outliving the interval never triggers a reset.
		for (int i = 0; i < s_lights.Size; i++) {
			const auto& e = s_lights.Lights[i];
			if (e.Light) {
				w.liveSnapshotHistogram[DemandStreakBucket(e.untouchedSamples)]++;
				w.stallHistogram[StallBucket(e.dirtyStallFrames)]++;
			}
		}

		logger::info(
			"[SCM] frustum audit: cand={:.1f} kept_sphere_out={:.1f} suspect={:.1f} per frame "
			"(margin {:.2f}, >={}f, non-VR, no sun)",
			w.candidates / frames, w.keptOut / frames, w.suspects / frames,
			kFrustumAuditMargin, kFrustumAuditStreak);
		logger::info(
			"[SCM] visibility headroom: slotted={:.1f} zero={:.1f} (subTap={:.1f} occludedOrHidden={:.1f}) "
			"skipEligible={:.1f} skips={:.1f} swapIn={:.1f} swapInAboveEps={:.1f} redrawsSaved={} "
			"budgetSaturated={}/{} saturatedFrames={} eps={} streak={} taps={} phase1={} skipActive={}",
			w.slotted / frames, w.zero / frames, w.subTap / frames,
			static_cast<double>(w.zero - w.subTap) / frames,
			w.skipEligible / frames, w.skips / frames, w.swapIn / frames, w.swapInAboveEps / frames,
			w.redrawsSaved, w.budgetSaturatedFrames, w.frames, w.saturatedFrames,
			kDemandUntouchedMaxRaw, EffectiveZeroDemandStreak(), EffectiveDemandTapCount(),
			true, s_settings.SkipZeroDemandRedraw);
		logger::info(
			"[SCM] demand streak histogram [0,1-2,3-7,8-15,16-31,32-63,64-127,128-255,256+]: "
			"reset=[{},{},{},{},{},{},{},{},{}] live=[{},{},{},{},{},{},{},{},{}]",
			w.resetHistogram[0], w.resetHistogram[1], w.resetHistogram[2], w.resetHistogram[3],
			w.resetHistogram[4], w.resetHistogram[5], w.resetHistogram[6], w.resetHistogram[7], w.resetHistogram[8],
			w.liveSnapshotHistogram[0], w.liveSnapshotHistogram[1], w.liveSnapshotHistogram[2],
			w.liveSnapshotHistogram[3], w.liveSnapshotHistogram[4], w.liveSnapshotHistogram[5],
			w.liveSnapshotHistogram[6], w.liveSnapshotHistogram[7], w.liveSnapshotHistogram[8]);
		logger::info(
			"[SCM] redraw stall: maxOfMax={} (slot={}) meanMax={:.1f} over{}={:.1f}/frame "
			"hist[0,1-2,3-7,8-15,16-44,45+]=[{},{},{},{},{},{}] demandRatio={:.2f} dueGate={}",
			w.stallMaxOfMax, w.stallWorstSlot, static_cast<double>(w.stallMaxSum) / frames,
			kStallReportThreshold, static_cast<double>(w.stallOver) / frames,
			w.stallHistogram[0], w.stallHistogram[1], w.stallHistogram[2],
			w.stallHistogram[3], w.stallHistogram[4], w.stallHistogram[5],
			w.demandRatioSum / frames, s_shadowDemand.redrawDueGate);
		w = DemandAuditWindow{};
	}

	/// What SkipZeroDemandRedraw would skip. The ceiling on any win this feature
	/// can produce, and the input the Q2 counterfactual removes.
	bool DemandSkipCandidate(const LightEntry& e)
	{
		if (!DemandSampleUsable())
			return false;
		const int32_t slot = DemandSlotFor(e);
		if (slot < 0 || e.LastDrawnFrame < 0)
			return false;
		return s_shadowDemand.maxLatest[slot] <= kDemandUntouchedMaxRaw &&
		       e.untouchedSamples >= EffectiveZeroDemandStreak();
	}

	/// Whether the lit-area cap holds this light at a quarter-size tile class.
	static bool LitCapsTile(const LightEntry& e)
	{
		return s_settings.DemandTileCap && e.litCapped && e.LastDrawnFrame >= 0 && DemandSampleUsable();
	}

	constexpr float kSplitRadiusTolerance = 0.10f;
	constexpr float kSplitPositionToleranceSq = 4.0f * 4.0f;
	constexpr uint8_t kPoseRebakeLatch = 8;
	constexpr uint8_t kMismatchesToRebake = 3;

	/// Tests whether a cached bake is still usable at this light's current transform and radius.
	static bool SplitPoseMatches(RE::BSShadowLight* light, const SplitState& st)
	{
		auto* ni = light->light.get();
		if (!TolerantSplit())
			return ni && st.bakePoseValid &&
			       ni->GetLightRuntimeData().radius.x == st.bakeRadius &&
			       ShadowOrigin(ni) == st.bakePos && ni->world.rotate == st.bakeRot;
		if (!ni || !st.bakePoseValid || ni->world.rotate != st.bakeRot || st.bakePinned != ShadowsFromRest() ||
			st.bakeAtRest != StaticFromRest(light))
			return false;
		const float radius = ni->GetLightRuntimeData().radius.x;
		const float tolerance = FlickerRadiusTolerance(FlickerRadiusBand(FlickerIntensityAmplitude(ni)), kSplitRadiusTolerance);
		const bool atRest = st.bakeAtRest && st.bakeInvProjValid;
		return std::abs(radius - st.bakeRadius) <= tolerance * st.bakeRadius &&
		       SplitBakeWithin(atRest, ShadowOrigin(ni), atRest ? RestOrigin(ni) : RE::NiPoint3{}, st.bakePos, st.bakeRest, kSplitPositionToleranceSq);
	}

	/// True when the shadow origin stands farther from the bake than the split tolerance, which only a bake judged at rest allows:
	/// an unwarped copy would then draw the shadow from where the flame was.
	static bool BakeBeyondCopyTolerance(RE::BSShadowLight* light, const SplitState& st)
	{
		auto* ni = light->light.get();
		return ni && ShadowOrigin(ni).GetSquaredDistance(st.bakePos) > kSplitPositionToleranceSq;
	}

	/// Factor taking baked depth (normalised by the bake radius) to the live radius.
	static float StaticDepthScale(RE::BSShadowLight* light, const SplitState& st)
	{
		if (!TolerantSplit())
			return 1.0f;
		const auto* ni = light->light.get();
		const float radius = ni ? ni->GetLightRuntimeData().radius.x : 0.0f;
		return radius > 0.0f ? st.bakeRadius / radius : 1.0f;
	}

	/// Shared cache-validity check for caster selection and sleeping shadows.
	static bool SplitDynamicOnlyEligible(RE::BSShadowLight* light, const SplitState& st, bool staticValid)
	{
		if (!StaticAtlasReady())
			return false;
		if (st.splitExcluded || st.bakeQueued || !staticValid || CarrierBody(light))
			return false;
		// Static and dynamic depths must use the same projection and radius.
		return SplitPoseMatches(light, st);
	}

	/// Tests whether a scale change alone forces a redraw: only a larger requested class
	/// can, and only when the retained tile does not already serve that class.
	static bool ScaleChangeNeedsRedraw(const LightEntry& e, int32_t slot)
	{
		return e.pendingScale > e.renderedScale &&
		       !(AtlasActive() && SlotTileFits(slot, e.pendingScale));
	}

	/// Schedule-time sleep predicate: every condition proving this light's
	/// redraw would reproduce the tile it already holds, so the scheduler
	/// skips it outright (no accumulate, no budget, no render). Slot state is
	/// re-read every frame so an atlas reclaim or realloc wakes the light.
	static bool SleepSkipEligible(const LightEntry& e, int32_t slot, int32_t now)
	{
		if (e.LastDrawnFrame < 0 || SlotStaticCompositePending(slot))
			return false;
		// A staged promotion must rerender before the light may sleep.
		if (ScaleChangeNeedsRedraw(e, slot))
			return false;
		const auto it = s_splitState.find(e.Light);
		if (it == s_splitState.end())
			return false;
		const SplitState& st = it->second;
		// A pending static-set divergence or an observed mover means the
		// next accumulate would change the tile.
		if (st.mismatchStreak != 0 || st.sawDynamicLastAccum)
			return false;
		// The player's pose animation changes the tile without touching any
		// signal a sleeping light re-checks -- never sleep a light the
		// player stands in.
		if (PlayerWithinLightRadius(e.Light, kPlayerCasterReachUnits))
			return false;
		uint64_t bakedHash = 0;
		bool staticValid = false;
		if (!GetSlotStaticState(slot, bakedHash, staticValid))
			return false;
		AtlasTileTexels tile{};
		if (!GetSlotTileTexels(slot, tile) || !tile.contentValid)
			return false;
		if (!SplitDynamicOnlyEligible(e.Light, st, staticValid))
			return false;
		// A held tile was drawn at the exact bake pose, so drifted depth scale or position must wake it.
		if (StaticDepthScale(e.Light, st) != 1.0f ||
			ShadowOrigin(e.Light->light.get()) != st.bakePos)
			return false;
		// Staleness backstop: never skip once the backstop redraw is due,
		// and keep pressing for it every frame until the budget grants it.
		if (now - e.LastDrawnFrame >= kSleepRedrawIntervalFrames)
			return false;
		if (((now + slot * kSleepStaggerStride) % kSleepRedrawIntervalFrames) == 0)
			return false;
		return true;
	}

	/// Skips an unsampled tile only after pending allocation and static-composite work completes.
	static bool DemandSkipEligible(const LightEntry& e, int32_t slot, int32_t now)
	{
		if (!s_settings.SkipZeroDemandRedraw || SlotStaticCompositePending(slot))
			return false;
		// Unmeasured, stale or cluster-saturated all read as fully visible.
		if (!DemandSampleUsable())
			return false;
		const int32_t demandSlot = DemandSlotFor(e);
		if (demandSlot < 0)
			return false;
		// The atlas tile is keyed by the pool slot, the demand array by e.Index;
		// divergence between the two suppresses one light's redraw on another's
		// visibility. Debug-only: GetShadowSlot is a linear scan.
		assert(slot == e.Index && e.Index == GetShadowSlot(e.Light));
		if (e.LastDrawnFrame < 0)
			return false;
		// A staged promotion must rerender before the light may be skipped.
		if (ScaleChangeNeedsRedraw(e, slot))
			return false;
		AtlasTileTexels tile{};
		if (!GetSlotTileTexels(slot, tile) || !tile.contentValid)
			return false;
		// "Never measured" is structurally distinct from "measured absent": new
		// lights and newly installed slots start the streak at zero.
		if (e.untouchedSamples < EffectiveZeroDemandStreak())
			return false;
		if (s_shadowDemand.maxLatest[demandSlot] > kDemandUntouchedMaxRaw)
			return false;
		// Staleness backstop: never skip once the backstop redraw is due, and
		// keep pressing for it every frame until the budget grants it.
		if (now - e.LastDrawnFrame >= kZeroDemandRedrawIntervalFrames)
			return false;
		if (((now + slot * kSleepStaggerStride) % kZeroDemandRedrawIntervalFrames) == 0)
			return false;
		return true;
	}

	// Light enable / disable helpers.

	bool EnableInputs::operator==(const EnableInputs& o) const
	{
		for (int r = 0; r < 3; ++r)
			for (int c = 0; c < 3; ++c)
				if (rotate.entry[r][c] != o.rotate.entry[r][c])
					return false;
		return translate.x == o.translate.x && translate.y == o.translate.y && translate.z == o.translate.z &&
		       radius == o.radius && fade == o.fade && hidden == o.hidden && dynamic == o.dynamic &&
		       portalStrict == o.portalStrict && portalGraph == o.portalGraph && roomCount == o.roomCount;
	}

	// Flicker drift a converted light's engine enable walk absorbs. The walk
	// reads fade only as an on/off threshold and the rotation only for strict
	// portal lights; room and geometry membership move with position and
	// radius, so a drift past these bounds, or the refresh interval, re-enables.
	constexpr float kConvertReEnableDriftSq = 1.0f;
	constexpr float kConvertReEnableRadiusFraction = 0.02f;
	constexpr std::uint32_t kConvertReEnableRefreshFrames = 8;
	constexpr float kFadeOnThreshold = 0.05f;

	constexpr float kWarpEdgeErrOnPx = 1.0f;
	constexpr float kWarpEdgeErrOffPx = 0.5f;
	constexpr uint32_t kWarpOffFrames = 8;
	constexpr float kWarpNearClampUnits = 35.0f;
	/// The nearest an occluder is taken to stand from a flame when the gate judges a shadow edge's shift.
	constexpr float kWarpNearOccluderUnits = 16.0f;
	constexpr uint32_t kWarpZeroDemandSamples = 30;

	/// Staggered per light so the periodic refreshes do not land on one frame.
	static std::uint32_t ReEnableInterval(const RE::BSShadowLight* light)
	{
		return kConvertReEnableRefreshFrames + static_cast<std::uint32_t>((reinterpret_cast<std::uintptr_t>(light) >> 4) % kConvertReEnableRefreshFrames);
	}

	/// Flicker-tolerant match against the last-enabled snapshot.
	static bool EnableInputsEquivalent(const EnableInputs& a, const EnableInputs& b)
	{
		if (a.hidden != b.hidden || a.dynamic != b.dynamic || a.portalStrict != b.portalStrict ||
			a.portalGraph != b.portalGraph || a.roomCount != b.roomCount ||
			(a.fade > kFadeOnThreshold) != (b.fade > kFadeOnThreshold))
			return false;
		if (a.portalStrict) {
			for (int r = 0; r < 3; ++r)
				for (int c = 0; c < 3; ++c)
					if (a.rotate.entry[r][c] != b.rotate.entry[r][c])
						return false;
		}
		const float dx = a.translate.x - b.translate.x, dy = a.translate.y - b.translate.y, dz = a.translate.z - b.translate.z;
		return dx * dx + dy * dy + dz * dz <= kConvertReEnableDriftSq &&
		       std::abs(a.radius - b.radius) <= std::max(1.0f, kConvertReEnableRadiusFraction * a.radius);
	}

	/// Caller holds s_portalGraphMutex shared, so the graph pointer stays valid.
	static EnableInputs CaptureEnableInputs(RE::BSShadowLight* light, RE::ShadowSceneNode* ssn)
	{
		EnableInputs in;
		if (const auto* ni = light->light.get()) {
			in.translate = ni->world.translate;
			in.rotate = ni->world.rotate;
			const auto& lightData = ni->GetLightRuntimeData();
			in.radius = lightData.radius.x;
			in.fade = lightData.fade;
			in.hidden = ni->GetFlags().any(RE::NiAVObject::Flag::kHidden);
		}
		in.dynamic = light->dynamic;
		in.portalStrict = light->portalStrict;
		if (const auto* graph = ssn->GetRuntimeData().portalGraph) {
			in.portalGraph = graph;
			in.roomCount = graph->rooms.size();
		}
		return in;
	}

	static void EraseFromConvertList(RE::BSShadowLight* light)
	{
		bool erased = false;
		{
			std::unique_lock lock(s_normalConvertMutex);
			const auto it = std::find_if(s_normalConvert.begin(), s_normalConvert.end(),
				[&](const ConvertedLight& c) { return c.light == light; });
			if (it != s_normalConvert.end()) {
				s_normalConvert.erase(it);
				erased = true;
			}
		}
		if (erased)
			GameClearGeometryList(light);
	}

	void DisableLight(RE::BSShadowLight* light)
	{
		EraseFromConvertList(light);
		auto* cull = light->cullingProcess;
		if (cull && cull->portalGraphEntry)
			GameClearPortalVisibility(reinterpret_cast<RE::BSPortalGraphEntry*>(cull->portalGraphEntry));
		light->ReturnShadowmaps();
	}

	// Activates a light as a normal (non-shadow) light without allocating a shadow
	// slot. Separate Tracy sub-zones for re-enable vs. first-conversion paths so a
	// capture distinguishes steady-state cost from fresh-conversion cost.
	void ConvertLight(RE::BSShadowLight* light, RE::ShadowSceneNode* ssn, bool isNS)
	{
		// Already converted: re-enable only when an input of the engine walk changed.
		ConvertedLight known{};
		bool isKnown = false;
		{
			std::shared_lock lock(s_normalConvertMutex);
			const auto it = std::find_if(s_normalConvert.begin(), s_normalConvert.end(),
				[&](const ConvertedLight& c) { return c.light == light; });
			if (it != s_normalConvert.end()) {
				known = *it;
				isKnown = true;
			}
		}
		EnableInputs now{};
		std::uint32_t enableFrame = 0;
		if (isKnown) {
			now = CaptureEnableInputs(light, ssn);
			if (known.enableValid && known.lastEnable == now) {
				s_convertReEnableSkipped.fetch_add(1, std::memory_order_relaxed);
				return;
			}
			enableFrame = globals::state ? globals::state->frameCountAtomic.load(std::memory_order_relaxed) : 0u;
			if (known.enableValid && enableFrame - known.lastEnableFrame < ReEnableInterval(light) && EnableInputsEquivalent(known.lastEnable, now)) {
				s_convertReEnableSkipped.fetch_add(1, std::memory_order_relaxed);
				s_convertReEnableToleranceSkipped.fetch_add(1, std::memory_order_relaxed);
				return;
			}
		}

		// EnableLight asks IsShadowLight at both ends of its geometry walk.
		auto& scene = ssn->GetRuntimeData();
		RE::BSSpinLockGuard guard(scene.lightQueueLock);
		if (std::any_of(scene.lightQueueRemove.begin(), scene.lightQueueRemove.end(),
				[&](const auto& queued) { return queued.get() == light; }))
			return;

		if (isKnown) {
			ZoneNamedN(zReEnable, "SCM::Engine::ConvertLight::ReEnable", true);
			GameEnableLight(ssn, light);
			{
				std::unique_lock lock(s_normalConvertMutex);
				const auto it = std::find_if(s_normalConvert.begin(), s_normalConvert.end(),
					[&](const ConvertedLight& c) { return c.light == light; });
				if (it != s_normalConvert.end()) {
					it->lastEnable = now;
					it->enableValid = true;
					it->lastEnableFrame = enableFrame;
				}
			}
			s_convertReEnableRun.fetch_add(1, std::memory_order_relaxed);
			return;
		}

		// First conversion this session: release shadow resources, register.
		ZoneNamedN(zFirstConv, "SCM::Engine::ConvertLight::FirstConvert", true);
		auto* cull = GetLightCullingProcess(light);
		if (cull && cull->portalGraphEntry)
			GameClearPortalVisibility(reinterpret_cast<RE::BSPortalGraphEntry*>(cull->portalGraphEntry));
		light->ReturnShadowmaps();

		ConvertedLight entry{ light, isNS };
		entry.niLight = light->light.get();
		{
			std::unique_lock lock(s_normalConvertMutex);
			s_normalConvert.push_back(entry);
		}
		GameEnableLight(ssn, light);
		const EnableInputs inputs = CaptureEnableInputs(light, ssn);
		std::unique_lock lock(s_normalConvertMutex);
		const auto it = std::find_if(s_normalConvert.begin(), s_normalConvert.end(),
			[&](const ConvertedLight& c) { return c.light == light; });
		if (it != s_normalConvert.end()) {
			it->lastEnable = inputs;
			it->enableValid = true;
		}
	}

	// Reset a promoted light's descriptor pool-slot indices to kNONE. BSShadowParabolicLight is
	// allocated non-zeroed and no ctor writes them; the VR engine indexes the depth-stencil pool
	// by the garbage -> nvwgf2umx OOB walk on teardown. kNONE forces re-allocation. Must run for
	// EVERY promoted light, incl. ones never EnableLight'd (else teardown reads the garbage).
	static void InitPromotedDescriptorSlots(RE::BSShadowLight* light)
	{
		if (!light)
			return;
		int32_t idx = s_lights.FindLight(light, s_settings.ShadowLightCount);
		if (idx < 0)
			idx = 0;
		if (globals::game::isVR) {
			auto& vrData = light->GetVRRuntimeData();
			for (auto& desc : vrData.shadowmapDescriptors) {
				desc.renderTarget = RE::RENDER_TARGET_DEPTHSTENCIL::kNONE;
				desc.vrRenderTarget[0] = RE::RENDER_TARGET_DEPTHSTENCIL::kNONE;
				desc.vrRenderTarget[1] = RE::RENDER_TARGET_DEPTHSTENCIL::kNONE;
				desc.shadowmapIndex = static_cast<uint32_t>(idx);
			}
			for (auto& desc : vrData.focusShadowmapDescriptors) {
				desc.vrRenderTarget[0] = RE::RENDER_TARGET_DEPTHSTENCIL::kNONE;
				desc.vrRenderTarget[1] = RE::RENDER_TARGET_DEPTHSTENCIL::kNONE;
			}
		} else {
			for (auto& desc : light->GetRuntimeData().shadowmapDescriptors) {
				desc.renderTarget = RE::RENDER_TARGET_DEPTHSTENCIL::kNONE;
				desc.shadowmapIndex = static_cast<uint32_t>(idx);
			}
		}
	}

	static int32_t s_lastPlayerMotionFrame = -1;
	static bool s_playerWasMoving = false;

	/// How far a body turns before its shadow pose counts as changed.
	constexpr float kPoseTurnRadians = 0.005f;

	/// True while a hand's spell moves the arms: winding up, charging or releasing; not held ready or held in a concentration cast.
	static bool CastAnimates(const RE::MagicCaster* a_caster)
	{
		if (!a_caster || !a_caster->currentSpell)
			return false;
		const auto state = a_caster->state.get();
		if (state == RE::MagicCaster::State::kNone || state == RE::MagicCaster::State::kReady)
			return false;
		return state != RE::MagicCaster::State::kCasting ||
		       a_caster->currentSpell->GetCastingType() != RE::MagicSystem::CastingType::kConcentration;
	}

	/// How far a bone that shapes a body's silhouette moves against its root before its shadow pose counts as changed: past what a
	/// point light's depth bias hides, the body shadows itself from the old pose.
	constexpr float kPoseBoneUnits = 0.25f;

	/// The skeleton bones that shape a body's silhouette: crouching, sitting, staggering or a gesture moves them against the root.
	constexpr std::array kPoseBoneNames{ "NPC Pelvis [Pelv]", "NPC Spine2 [Spn2]", "NPC Head [Head]", "NPC L Forearm [LLar]",
		"NPC R Forearm [RLar]", "NPC L Hand [LHnd]", "NPC R Hand [RHnd]", "NPC L Calf [LClf]", "NPC R Calf [RClf]", "NPC L Foot [Lft ]",
		"NPC R Foot [Rft ]" };

	/// A body's silhouette bones, found once per 3D, and where they stood against the root at its last pose change.
	struct PoseBones
	{
		RE::NiPointer<RE::NiAVObject> root;
		std::array<RE::NiPointer<RE::NiAVObject>, kPoseBoneNames.size()> bones;
		std::array<RE::NiPoint3, kPoseBoneNames.size()> reference{};
		bool referenceValid = false;
	};

	/// A body's heading and bones at its last pose change, and whether it was changing shape on the frame it was last seen.
	struct BodyPose
	{
		std::optional<float> heading;
		PoseBones bones;
		bool wasMoving = false;
		int32_t seenFrame = -1;
	};
	BodyPose s_playerPose;
	/// Every other actor within a seated light's reach on the last scheduling pass, by form ID.
	std::unordered_map<RE::FormID, BodyPose> s_actorPoses;

	/// True when a silhouette bone of the actor moved past kPoseBoneUnits against the root since its last pose change.
	static bool BonesMoved(RE::Actor& a_actor, PoseBones& a_pose)
	{
		auto* root = a_actor.Get3D(false);
		if (!root) {
			a_pose = {};
			return false;
		}
		if (a_pose.root.get() != root) {
			static const auto boneKeys = [] {
				std::array<RE::BSFixedString, kPoseBoneNames.size()> keys;
				for (size_t i = 0; i < keys.size(); ++i)
					keys[i] = kPoseBoneNames[i];
				return keys;
			}();
			a_pose.root = RE::NiPointer<RE::NiAVObject>(root);
			for (size_t i = 0; i < kPoseBoneNames.size(); ++i)
				a_pose.bones[i] = RE::NiPointer<RE::NiAVObject>(root->GetObjectByName(boneKeys[i]));
			// A creature's skeleton names its bones its own way: its race's torso and head nodes stand in.
			const auto* race = a_actor.GetRace();
			if (race && race->bodyPartData && std::ranges::none_of(a_pose.bones, [](const auto& bone) { return static_cast<bool>(bone); })) {
				size_t slot = 0;
				for (const auto part : { RE::BGSBodyPartDefs::LIMB_ENUM::kTorso, RE::BGSBodyPartDefs::LIMB_ENUM::kHead })
					if (const auto* bodyPart = race->bodyPartData->parts[part]; bodyPart && !bodyPart->nodeName.empty())
						a_pose.bones[slot++] = RE::NiPointer<RE::NiAVObject>(root->GetObjectByName(bodyPart->nodeName));
			}
			a_pose.referenceValid = false;
		}
		const auto toRoot = root->world.Invert();
		std::array<RE::NiPoint3, kPoseBoneNames.size()> now{};
		for (size_t i = 0; i < now.size(); ++i)
			if (const auto& bone = a_pose.bones[i])
				now[i] = toRoot * bone->world.translate;
		// First sight only takes the reference: a body already walking, turning or casting counts through PoseChanging.
		const bool moved = a_pose.referenceValid && AnyPointMovedPast(now, a_pose.reference, kPoseBoneUnits);
		if (moved || !a_pose.referenceValid) {
			a_pose.reference = now;
			a_pose.referenceValid = true;
		}
		return moved;
	}

	/// Drops the player's heading and bone references, so the next pose check takes new ones.
	static void ForgetPlayerPose()
	{
		s_playerPose = {};
	}

	/// True while the actor's body changes shape: walking, turning, in the air, swinging, drawing or sheathing, casting, or any
	/// other move of the bones that shape their silhouette.
	static bool PoseChanging(RE::Actor& a_actor, BodyPose& a_pose)
	{
		const float heading = a_actor.GetAngleZ();
		const bool turned = a_pose.heading && HeadingTurnedPast(heading, *a_pose.heading, kPoseTurnRadians);
		if (turned || !a_pose.heading)
			a_pose.heading = heading;
		const bool bonesMoved = BonesMoved(a_actor, a_pose.bones);
		const auto* state = a_actor.AsActorState();
		const auto weapon = state ? state->GetWeaponState() : RE::WEAPON_STATE::kSheathed;
		const auto attack = state ? state->GetAttackState() : RE::ATTACK_STATE_ENUM::kNone;
		// A bow held at full draw keeps its pose until the release.
		const bool swinging = attack != RE::ATTACK_STATE_ENUM::kNone && attack != RE::ATTACK_STATE_ENUM::kBowDrawn;
		const auto& casters = a_actor.GetActorRuntimeData().magicCasters;
		return turned || bonesMoved || a_actor.IsMoving() || a_actor.IsInMidair() || swinging ||
		       (weapon != RE::WEAPON_STATE::kSheathed && weapon != RE::WEAPON_STATE::kDrawn) ||
		       std::ranges::any_of(casters, [](const RE::MagicCaster* c) { return CastAnimates(c); });
	}

	/// Fills `a_out` with every seated point-light entry, leaving out those the camera has left when `a_skipCameraHold`.
	static void GatherSeatedLights(std::vector<LightEntry*>& a_out, bool a_skipCameraHold)
	{
		a_out.clear();
		const int end = std::min(s_lights.Size, s_lights.PointLightEnd(s_settings.ShadowLightCount));
		for (int i = s_lights.PointLightFirst(); i < end; i++)
			if (auto& e = s_lights.Lights[i]; e.Light && !(a_skipCameraHold && s_cameraHold.count(e.Light)))
				a_out.push_back(&e);
	}

	static bool OwnSphereInFrustum(const RE::NiPoint3& centre, float radius, float& nearestEyeDistance);

	/// Visits each actor of the high and middle-high process lists: the lower two hold the actors outside the loaded cells,
	/// which have no 3D.
	template <class Visit>
	static void ForEachProcessedActor(Visit&& a_visit)
	{
		auto* lists = RE::ProcessLists::GetSingleton();
		if (!lists)
			return;
		for (const auto* handles : { &lists->highActorHandles, &lists->middleHighActorHandles })
			for (const auto& handle : *handles)
				if (const auto actor = handle.get())
					a_visit(actor.get());
	}

	/// Stamps each seated light reaching an actor other than the player whose body is on screen and changed shape this frame or
	/// the last, so the light's kept tile is redrawn before it shows that body's old pose on its new one.
	static void TrackActorPoses(int32_t now)
	{
		ZoneScopedN("SCM::TrackActorPoses");
		static std::vector<LightEntry*> seated;
		GatherSeatedLights(seated, false);
		if (!seated.empty()) {
			auto* player = globals::game::player;
			static std::vector<LightEntry*> reached;
			ForEachProcessedActor([&](RE::Actor* actor) {
				// Only a body on screen shows its own shadow drawn from an old pose.
				const auto* body = actor != player ? actor->Get3D(false) : nullptr;
				float eyeDistance = 0.0f;
				if (!body || !OwnSphereInFrustum(body->worldBound.center, body->worldBound.radius, eyeDistance))
					return;
				const auto pos = actor->GetPosition();
				reached.clear();
				for (auto* e : seated)
					if (WithinLightRadius(e->Light, pos, kPlayerCasterReachUnits))
						reached.push_back(e);
				if (reached.empty())
					return;
				auto& pose = s_actorPoses[actor->GetFormID()];
				pose.seenFrame = now;
				const bool moving = PoseChanging(*actor, pose);
				if (moving || pose.wasMoving)
					for (auto* e : reached)
						e->actorMotionFrame = now;
				pose.wasMoving = moving;
			});
		}
		std::erase_if(s_actorPoses, [now](const auto& entry) { return entry.second.seenFrame != now; });
	}

	static bool NeedsPlayerPose(const LightEntry& entry)
	{
		return entry.playerProtected && s_lastPlayerMotionFrame >= 0 &&
		       GetSampledCasterFrame(entry.Index) < s_lastPlayerMotionFrame && PlayerWithinLightRadius(entry.Light, kPlayerCasterReachUnits);
	}

	/// True when a seated light's tile was sampled before the last pose change of a body it reaches: the player's or another actor's.
	static bool NeedsPose(const LightEntry& entry)
	{
		return NeedsPlayerPose(entry) || (s_settings.ProtectPlayerShadows && GetSampledCasterFrame(entry.Index) < entry.actorMotionFrame);
	}

	/// Frames a light's mover list serves its movers-only redraws before a full walk must renew it.
	constexpr uint32_t kMoverListFrames = 120;

	/// The light whose room roots a movers-only redraw swapped for its movers', and those roots: kept outside the walk's frame so
	/// the SEH backstop around EnableLight can put them back when the engine walk faults.
	struct MoverWalkSwap
	{
		RE::BSShadowLight* light = nullptr;
		std::vector<RE::NiPointer<RE::NiAVObject>> saved;
		std::vector<RE::NiAVObject*> roots;
	};
	MoverWalkSwap s_moverWalkSwap;

	static void RestoreMoverWalkRoots()
	{
		auto& swap = s_moverWalkSwap;
		if (!swap.light)
			return;
		auto& sceneRoots = swap.light->GetRuntimeData().sceneAccumArray;
		sceneRoots.clear();
		for (auto& root : swap.saved)
			sceneRoots.push_back(root);
		swap.saved.clear();
		swap.light = nullptr;
	}

	/// The 3D of every loaded actor but the player and of every projectile, with their form IDs sorted, gathered once per
	/// scheduling pass for its movers-only walks and released when the pass ends.
	struct PassMoverRoots
	{
		std::vector<RE::NiPointer<RE::NiAVObject>> roots;
		std::vector<RE::FormID> owners;
		bool gathered = false;
	};
	PassMoverRoots s_passMoverRoots;

	static void GatherMoverRoots(PassMoverRoots& pass)
	{
		ZoneScopedN("SCM::GatherMoverRoots");
		auto* player = globals::game::player;
		const auto take = [&](RE::TESObjectREFR& ref) {
			if (auto* body = ref.Get3D()) {
				pass.roots.emplace_back(body);
				pass.owners.push_back(ref.GetFormID());
			}
		};
		if (auto* processLists = RE::ProcessLists::GetSingleton()) {
			processLists->ForAllActors([&](RE::Actor* actor) {
				if (actor != player)
					take(*actor);
				return RE::BSContainer::ForEachResult::kContinue;
			});
		}
		if (auto* manager = RE::Projectile::Manager::GetSingleton()) {
			static std::vector<RE::ProjectileHandle> handles;
			handles.clear();
			{
				RE::BSSpinLockGuard lock(manager->projectileLock);
				handles.assign(manager->unlimited.begin(), manager->unlimited.end());
				handles.insert(handles.end(), manager->limited.begin(), manager->limited.end());
				handles.insert(handles.end(), manager->pending.begin(), manager->pending.end());
			}
			for (const auto& handle : handles)
				if (const auto projectile = handle.get())
					take(*projectile);
		}
		std::ranges::sort(pass.owners);
	}

	static const PassMoverRoots& MoverRootsThisPass()
	{
		auto& pass = s_passMoverRoots;
		if (!pass.gathered) {
			pass.gathered = true;
			GatherMoverRoots(pass);
		}
		return pass;
	}

	static void ReleaseMoverRootsOfPass()
	{
		s_passMoverRoots.roots.clear();
		s_passMoverRoots.owners.clear();
		s_passMoverRoots.gathered = false;
	}

	/// A pose refresh's walk over the cached statics: the engine's own accumulate run once over the 3D of the player, the listed
	/// movers and every actor or projectile whose bound reaches the light, swapped into the light's root array (flat only).
	static bool AccumulateMovers(RE::BSShadowLight* light, uint32_t slot, const std::vector<RE::FormID>& movers)
	{
		auto& swap = s_moverWalkSwap;
		auto& sceneRoots = light->GetRuntimeData().sceneAccumArray;
		{
			// Closed before the engine walk: a fault there leaves through the SEH backstop, past any open zone.
			ZoneScopedN("SCM::AccumulateMovers");
			swap.roots.clear();
			auto add = [&](RE::NiAVObject* root) {
				// A 3D out of the scene, or outside the room roots a full walk keeps to, is never met by the full walk.
				if (!root || !root->parent ||
					(!sceneRoots.empty() && std::ranges::none_of(sceneRoots, [&](const auto& room) { return HangsUnder(root, room.get()); })))
					return;
				// A root under another one (an arrow stuck in a body) would append its casters twice.
				if (std::ranges::any_of(swap.roots, [&](const auto* added) { return HangsUnder(root, added); }))
					return;
				std::erase_if(swap.roots, [&](const auto* added) { return HangsUnder(added, root); });
				swap.roots.push_back(root);
			};
			auto* player = globals::game::player;
			add(player ? player->Get3D(false) : nullptr);
			for (const auto id : movers) {
				auto* ref = RE::TESForm::LookupByID<RE::TESObjectREFR>(id);
				if (ref && ref != player)
					add(ref->Get3D());
			}
			if (const auto* ni = light->light.get()) {
				const float lightRadius = ni->GetLightRuntimeData().radius.x;
				for (const auto& body : MoverRootsThisPass().roots) {
					const float reach = lightRadius + body->worldBound.radius;
					if (body->worldBound.center.GetSquaredDistance(ni->world.translate) < reach * reach)
						add(body.get());
				}
			}
			if (swap.roots.empty())
				return false;
		}
		swap.light = light;
		swap.saved.assign(sceneRoots.begin(), sceneRoots.end());
		sceneRoots.clear();
		for (auto* root : swap.roots)
			sceneRoots.push_back(RE::NiPointer<RE::NiAVObject>(root));
		uint32_t count = slot;
		light->Accumulate(count, slot, nullptr);
		RestoreMoverWalkRoots();
		return true;
	}

	/// The step a still caster's bound centre must cross before the scene fingerprint changes.
	constexpr float kSceneCasterStepUnits = 1.0f;

	/// Hash of the light's attached casters that only a full walk covers, from its geometry list as the engine keeps it:
	/// unchanged since the light's last full walk means a pose refresh may walk just the movers.
	static std::uint64_t ComputeSceneGeomHash(RE::BSShadowLight* light, const std::vector<RE::FormID>& movers)
	{
		ZoneScopedN("SCM::SceneGeomHash");
		std::uint64_t h = 0x9e3779b97f4a7c15ull;
		if (!light)
			return h;
		// The casters a movers-only walk draws itself: the player's, the gathered actors' and projectiles', the listed movers'.
		const auto& gathered = MoverRootsThisPass().owners;
		const auto* player = globals::game::player;
		ForEachAttachedGeometry(light, [&](RE::BSGeometry* ts) {
			const auto* owner = ts->GetUserData();
			if (owner && (owner == player || std::ranges::binary_search(gathered, owner->GetFormID()) ||
							 std::ranges::find(movers, owner->GetFormID()) != movers.end()))
				return;
			// A caster with no pass (a particle, a fading object) changes the hash only as it gains or loses its pass.
			h = CastsNoShadowPass(*ts) ? FoldCasterId(h, ts) : FoldCaster(h, ts, kSceneCasterStepUnits);
		});
		return h;
	}

	static void EnableLight(RE::BSShadowLight* light, RE::NiCamera* camera,
		RE::ShadowSceneNode* ssn, int slotIndex, const RE::NiAVObject* carrier)
	{
		EraseFromConvertList(light);

		WithCarrierFacing(light, carrier, [&] { GameEnableLight(ssn, light); });
		GameSetShadowCasterSlot(ssn, light, *GetAccumLightSlot(), 1);

		{
			uint32_t mi = *GetMaskIndex();
			ShadowField(light, maskIndex) = mi;
			*GetMaskIndex() = mi + 1;
		}

		auto* nilight = light->light.get();
		if (nilight) {
			auto lpos = nilight->world.translate;
			auto cpos = camera->world.translate;
			auto delta = lpos - cpos;
			float dx = delta.x, dy = delta.y, dz = delta.z;
			float dist = lpos.GetDistance(cpos);
			float radius = nilight->GetLightRuntimeData().radius.x;

			float left, right, top, bottom;

			if (dist >= radius + camera->GetNearPlane()) {
				float inv = 1.0f / dist;
				const RE::NiPoint4 coord{
					lpos.x - dx * radius * inv,
					lpos.y - dy * radius * inv,
					lpos.z - dz * radius * inv,
					radius
				};
				RE::NiPoint3 r1, r2;
				camera->CalculateFrustumOverlap(&coord, &r1, &r2, 0.00001f);

				float vw = (float)*globals::game::viewWidth;
				float vh = (float)*globals::game::viewHeight;
				if (globals::game::isVR) {
					vw *= GetVRDRSWidthRatio();
					vh *= GetVRDRSHeightRatio();
				}

				left = (r1.x + 1.0f) * 0.5f * vw;
				right = (r2.x + 1.0f) * 0.5f * vw;
				top = (1.0f - (r1.y + 1.0f) * 0.5f) * vh;
				bottom = (1.0f - (r2.y + 1.0f) * 0.5f) * vh;
			} else {
				// Light contains the camera: use full screen.
				if (const uint32_t slot = *GetAccumLightSlot(); slot < kShadowMaskBits)
					*GetShadowMask() |= 1u << slot;
				left = right = top = bottom = -1.0f;
			}

			ShadowField(light, projectedBoundingBox) =
				RE::NiRect<uint32_t>((uint32_t)(int32_t)left, (uint32_t)(int32_t)right, (uint32_t)(int32_t)top, (uint32_t)(int32_t)bottom);
		}

		// Publish the light so the AppendVirtual hook can contribution-cull its
		// casters (RAII-cleared after); pick this accumulate's filter mode
		// BEFORE it runs -- StaticOnly on a queued rebake, else DynamicOnly.
		{
			// A carried light's camera faces its holder, which the bake's pose does not record: it renders full.
			bool split = StaticAtlasReady() && !carrier && !FlickerUnwarped(light);
			const uint32_t nowFrame = globals::state ? globals::state->frameCountAtomic.load(std::memory_order_relaxed) : 0u;
			SplitState* st = &s_splitState[light];
			// A second accumulate this frame is skipped below, so it keeps the first call's split decision.
			const auto prior = s_lightAccumFrame.find(light);
			const bool repeatThisFrame = prior != s_lightAccumFrame.end() && prior->second.frame == nowFrame;
			if (!repeatThisFrame) {
				st->fullThisFrame = !split;
				st->bakeThisFrame = false;
			}
			CasterPass mode = repeatThisFrame ? st->accumMode : CasterPass::All;
			uint64_t bakedHash = 0;
			bool staticValid = false;
			bool staticEmpty = false;
			// A latch earned in another flicker mode says nothing about this one's drift, so a mode change retries at once.
			const bool latchModeChanged = st->bakePoseValid && (st->bakePinned != ShadowsFromRest() || st->bakeAtRest != StaticFromRest(light));
			if (split && !repeatThisFrame && st->splitExcluded &&
				(latchModeChanged || SplitLatchBackoff::RetryDue(nowFrame, st->latchedFrame, st->latchRetryFrames))) {
				st->splitExcluded = false;
				st->poseRebakes = 0;
				st->poseWindowStart = nowFrame;
				st->bakeQueued = true;
				// Left valid, the other mode's bake latches the light again and retries it every frame.
				if (latchModeChanged)
					st->bakePoseValid = false;
				st->latchRetryFrames = latchModeChanged ? SplitLatchBackoff::kInitialRetryFrames : SplitLatchBackoff::NextRetryFrames(st->latchRetryFrames);
				s_splitLatchRetryTotal.fetch_add(1, std::memory_order_relaxed);
			}
			if (split && !repeatThisFrame) {
				if (st->splitExcluded || (!TolerantSplit() && st->bakePoseValid && !SplitPoseMatches(light, *st))) {
					// Latched jitter light: the cache can never stay fresh for
					// it, so it renders full every redraw (no bake, no copy).
					st->bakeThisFrame = false;
					st->fullThisFrame = true;
					if (!st->splitExcluded) {
						s_splitLatchMismatchTotal.fetch_add(1, std::memory_order_relaxed);
						RetireSplitBake(*st);
						st->latchedFrame = nowFrame;
					}
					st->splitExcluded = true;
					split = false;
				}
			}
			if (split && !repeatThisFrame) {
				// The atlas slot owns what's baked, so a tile realloc (class
				// change) that drops the cache reads back as invalid here and
				// forces a rebake -- state keyed on the light alone would miss it.
				GetSlotStaticState(slotIndex, bakedHash, staticValid, &staticEmpty);
				const bool slotInRange = slotIndex >= 0 && slotIndex < s_lights.Size;
				mode = (slotInRange && SplitDynamicOnlyEligible(light, *st, staticValid)) ?
				           CasterPass::DynamicOnly :
				           CasterPass::StaticOnly;
				// A turning light (a swinging lantern) leaves its bake's rotation by the next frame, and a bake frame
				// keeps the previous frame's shadow, so it renders full until it holds still for a frame.
				if (auto* ni = light->light.get()) {
					const bool turning = st->bakePoseValid && ni->world.rotate != st->lastRot;
					st->lastRot = ni->world.rotate;
					if (mode == CasterPass::StaticOnly && turning) {
						st->bakeQueued = true;
						mode = CasterPass::All;
						st->fullThisFrame = true;
					}
				}
				// Bake budget: a hash-upset wave (scene entry, cell attach)
				// otherwise bakes every light in the same few frames and
				// starves the redraw budget. Deferred bakes stay queued; with
				// no valid seed the light renders full instead.
				const bool seedFits = staticValid && !st->bakeStale && SplitPoseMatches(light, *st);
				if (mode == CasterPass::StaticOnly &&
					(s_staticBakeCount.load(std::memory_order_relaxed) >= 2u ||
						(slotInRange && DefersBakeForPose(NeedsPose(s_lights.Lights[slotIndex]), NeedsPlayerPose(s_lights.Lights[slotIndex]), seedFits,
											st->mismatchStreak >= kMismatchesToRebake)))) {
					st->bakeQueued = true;
					if (seedFits) {
						mode = CasterPass::DynamicOnly;
					} else {
						mode = CasterPass::All;
						st->fullThisFrame = true;
					}
				}
				// Past the copy tolerance only a reprojection can seed the tile, and a movers-only accumulate cannot add
				// the still casters back, so a light that cannot be reprojected renders full.
				if (mode == CasterPass::DynamicOnly && BakeBeyondCopyTolerance(light, *st) && !PrepareStaticWarp(slotIndex)) {
					mode = CasterPass::All;
					st->fullThisFrame = true;
				}
				bool staleOnlyBake = false;
				if (mode == CasterPass::StaticOnly) {
					const bool poseMatches = st->bakePoseValid && SplitPoseMatches(light, *st);
					staleOnlyBake = !CountsTowardPoseLatch(st->bakeStale, staticValid, st->mismatchStreak, poseMatches);
					if (st->bakePoseValid && !poseMatches)
						s_splitLatchMismatchTotal.fetch_add(1, std::memory_order_relaxed);
					if (auto* ni = light->light.get()) {
						st->bakePos = ShadowOrigin(ni);
						st->bakeAtRest = StaticFromRest(light);
						st->bakeRest = RestOrigin(ni);
						st->bakePinned = ShadowsFromRest();
						if (TolerantSplit()) {
							// A pinned bake renders from the shadow camera's pose, not the live light's.
							RE::NiPoint3 cameraPos;
							if (GetShadowCameraPos(light, cameraPos))
								st->bakePos = cameraPos;
						}
						st->bakeRot = ni->world.rotate;
						st->bakeRadius = ni->GetLightRuntimeData().radius.x;
						st->bakePoseValid = true;
					}
					st->bakeQueued = false;
				}
				st->bakeThisFrame = (mode == CasterPass::StaticOnly);
				if (st->bakeThisFrame) {
					// A pose-stable light bakes once per window; kPoseRebakeLatch bakes in 300
					// frames means the cache never holds -- render full and stop it.
					if (nowFrame < st->poseWindowStart || nowFrame - st->poseWindowStart > 300u) {
						st->poseWindowStart = nowFrame;
						st->poseRebakes = 0;
					}
					if (!staleOnlyBake && ++st->poseRebakes >= (TolerantSplit() ? kPoseRebakeLatch : uint8_t{ 4 })) {
						if (!st->splitExcluded) {
							s_splitLatchWindowTotal.fetch_add(1, std::memory_order_relaxed);
							RetireSplitBake(*st);
						}
						st->splitExcluded = true;
						st->latchedFrame = nowFrame;
						st->bakeThisFrame = false;
						st->fullThisFrame = true;
						mode = CasterPass::All;
					} else {
						s_staticBakeCount.fetch_add(1, std::memory_order_relaxed);
						RetireSplitBake(*st);
						st->bakeUnproven = true;
					}
				}
				// posStep is coarse (16 units) on purpose: a 1-unit step would
				// re-hash on every flicker jitter, queueing a rebake per flicker.
				s_visitStaticHash = 0x9e3779b97f4a7c15ull;
				if (auto* ni = light->light.get())
					s_visitStaticHash = FoldLightPose(s_visitStaticHash, ni, 16.0f, TolerantSplit() ? RestOrigin(ni) : ShadowOrigin(ni));
				s_visitSteadyCenter = st->bakeRest;
				s_visitSteadyRadius = std::numeric_limits<float>::max();
				if (auto* ni = light->light.get(); ni && st->bakePoseValid && TolerantSplit())
					s_visitSteadyRadius = SteadyBakeReach(st->bakeRadius, FlickerRadiusBand(FlickerIntensityAmplitude(ni)), ShadowMovementAmplitude(ni), kSplitRadiusTolerance);
				s_visitBakeEpoch = st->bakeEpoch;
			}
			if (!repeatThisFrame)
				st->accumMode = mode;
			s_visitBakeStale = false;
			s_visitRim.clear();
			s_visitDynamicCount.store(0, std::memory_order_relaxed);
			s_visitStaticCount.store(0, std::memory_order_relaxed);
			s_cullPassMode.store(static_cast<int>(mode), std::memory_order_relaxed);

			if (camera)
				s_cullCameraPos = camera->world.translate;  // viewer, for the caster cull
			SetCurrentCullLight(light);
			struct ClearCullLight
			{
				~ClearCullLight()
				{
					SetCurrentCullLight(nullptr);
					// Unconditional reset: the split-path reset below is skipped
					// when `split` is false, which would otherwise leave a stale
					// DynamicOnly filtering the next walk.
					s_cullPassMode.store(static_cast<int>(CasterPass::All), std::memory_order_relaxed);
				}
			} clearGuard;

			uint32_t idx = static_cast<uint32_t>(slotIndex);
			// One Accumulate per light per frame (see s_lightAccumFrame): dedup
			// the ring-forming double and log which two slots collided.
			const uint32_t accumFrame =
				globals::state ? globals::state->frameCountAtomic.load(std::memory_order_relaxed) : 0u;
			bool skipAccumulate = false;
			if (auto [it, inserted] = s_lightAccumFrame.try_emplace(light, AccumulateRecord{ accumFrame, idx, light->light.get() }); !inserted) {
				skipAccumulate = it->second.frame == accumFrame;
				if (skipAccumulate) {
					static std::atomic<uint32_t> s_dupAccumCount{ 0 };
					const uint32_t n = s_dupAccumCount.fetch_add(1, std::memory_order_relaxed) + 1;
					if (n <= 8u || (n % 1000u) == 0u)
						logger::warn("[SCM] Skipped duplicate same-frame Accumulate (light={}, firstSlot={}, thisSlot={}, frame={}, n={})",
							(void*)light, it->second.slot, idx, accumFrame, n);
				} else {
					if (IsAccumulateUnrendered(light, it->second) && !ClearStaleAccumulatedPasses(light))
						skipAccumulate = true;
					else
						it->second = { accumFrame, idx, light->light.get() };
				}
			}
			if (s_lightAccumFrame.size() > 512)
				std::erase_if(s_lightAccumFrame, [&](const auto& kv) { return kv.second.frame != accumFrame && kv.first != s_accumulatedSun; });
			bool narrowWalk = false;
			if (!skipAccumulate) {
				// Rebuild missed attachments: the engine attaches geometry once
				// per geometry (kRenderUse latch), so a light created after scene
				// attach otherwise casts nothing forever.
				s_healAttached.clear();
				s_visitMoverRefs.clear();
				s_visitMoverSeen.clear();
				s_visitMoverUnrooted = false;
				// Only a split light on flat takes the movers-only walk, so only its full walk records the movers.
				s_visitCollectMovers = mode != CasterPass::All && !globals::game::isVR;
				const bool owesPose = slotIndex >= 0 && slotIndex < s_lights.Size && NeedsPose(s_lights.Lights[slotIndex]);
				std::optional<std::uint64_t> sceneHash;
				if (owesPose && !globals::game::isVR && mode == CasterPass::DynamicOnly && !repeatThisFrame && s_settings.CasterCullAngularMin <= 0.0f) {
					auto outcome = MoverWalk::kMovers;
					if (nowFrame - st->moversFrame > kMoverListFrames) {
						outcome = MoverWalk::kStaleList;
					} else if (st->moversUnrooted) {
						outcome = MoverWalk::kUnrooted;
					} else if (st->mismatchStreak != 0) {
						// Only whole walks count toward a rebake.
						outcome = MoverWalk::kSceneChanged;
					} else if (sceneHash = ComputeSceneGeomHash(light, st->moverRefs); *sceneHash != st->sceneGeomHash) {
						outcome = MoverWalk::kSceneChanged;
					} else {
						s_cpuAccumUs.fetch_add(TimeUs([&] { narrowWalk = AccumulateMovers(light, idx, st->moverRefs); }), std::memory_order_relaxed);
						if (!narrowWalk)
							outcome = MoverWalk::kNoRoots;
					}
					s_moverWalkByOutcome[static_cast<int>(outcome)].fetch_add(1, std::memory_order_relaxed);
				}
				if (!narrowWalk) {
					const bool healing = light->geomList.empty();
					s_accumRebuildAttach.store(healing, std::memory_order_relaxed);
					s_cpuAccumUs.fetch_add(TimeUs([&] { light->Accumulate(idx, idx, nullptr); }), std::memory_order_relaxed);
					s_accumRebuildAttach.store(false, std::memory_order_relaxed);
					// The hash taken before the walk still holds when the walk attached nothing and met the same movers.
					if (s_visitCollectMovers) {
						const bool hashHolds = sceneHash && !healing && st->moverRefs == s_visitMoverRefs;
						st->moverRefs = s_visitMoverRefs;
						st->moversUnrooted = s_visitMoverUnrooted;
						st->moversFrame = nowFrame;
						if (owesPose)
							st->sceneGeomHash = hashHolds ? *sceneHash : ComputeSceneGeomHash(light, st->moverRefs);
					} else {
						// No mover list was recorded, so the next movers-only walk waits for a full walk that records one.
						st->moversFrame = 0;
						st->moversUnrooted = true;
					}
				}
				s_cpuAccumN.fetch_add(1, std::memory_order_relaxed);
				s_splitAccumByMode[static_cast<int>(mode)].fetch_add(1, std::memory_order_relaxed);
				if (mode == CasterPass::DynamicOnly)
					st->bakeUnproven = false;
				*GetAccumLightSlot() += light->shadowMapCount;
			}

			if (!skipAccumulate)
				st->sawDynamicLastAccum = s_visitDynamicCount.load(std::memory_order_relaxed) != 0;
			if (split && !repeatThisFrame) {
				// A movers-only walk sees only the statics under its roots, so the full walk's static hash, rim and mismatch count stand.
				if (!narrowWalk)
					st->pendingHash = s_visitStaticHash;
				bool rimUntested = false;
				if (mode == CasterPass::StaticOnly && !skipAccumulate) {
					st->bakeSawStatic = s_visitStaticCount.load(std::memory_order_relaxed) != 0;
					std::swap(st->bakedRim, s_visitRim);
					st->rimDiffers = false;
				} else if (auto* ni = light->light.get(); ni && !skipAccumulate && !narrowWalk) {
					const Sphere<RE::NiPoint3> bake{ st->bakePos, st->bakeRadius };
					const Sphere<RE::NiPoint3> live{ ShadowOrigin(ni), ni->GetLightRuntimeData().radius.x };
					st->rimDiffers = SharedRimHash(s_visitRim, bake, live) != SharedRimHash(st->bakedRim, bake, live);
					rimUntested = RimPastReach(st->bakedRim, live);
				}
				if (mode == CasterPass::DynamicOnly && s_visitBakeStale) {
					st->bakeQueued = true;
					st->bakeStale = true;
				}
				// Queue a rebake only once the hash divergence PERSISTS (3
				// accumulates), so a flickering hash that oscillates back to the
				// baked value doesn't rebake, but a genuine set change does.
				if (mode == CasterPass::DynamicOnly && (st->pendingHash != bakedHash || st->rimDiffers)) {
					if (!narrowWalk && st->mismatchStreak < 0xFF)
						st->mismatchStreak++;
					// staticEmpty bypasses the hysteresis: it protects a GOOD
					// cache, not one that was never good.
					if (staticEmpty || st->mismatchStreak >= kMismatchesToRebake)
						st->bakeQueued = true;
				} else if (!narrowWalk && !(st->mismatchStreak != 0 && rimUntested)) {
					// A dimmer flame cannot see a rim caster that went missing, so it leaves a started confirmation standing.
					st->mismatchStreak = 0;
				}
				s_cullPassMode.store(static_cast<int>(CasterPass::All), std::memory_order_relaxed);
			}
		}

		// Extended mode: pre-set kNONE renderTarget so RenderCascade re-runs its
		// slot-allocation block (Hook_OverwriteShadowMapIndex); otherwise it keeps a
		// prior-frame slot and a light not redrawn this frame corrupts another's map.
		if (s_settings.ShadowLightCount > 4)
			InitPromotedDescriptorSlots(light);

		// Only apply lens flare when lensFlareData is non-null; calling it on parabolic lights
		// (null lensFlareData) registers them into the lens flare system, causing a crash
		// in the lens flare pass when it tries to dereference the null sprite data.
		if (light->lensFlareData)
			GameApplyLensFlare(light);
	}

	// Main shadow caster manager: replaces the game's
	// CalculateActiveShadowCasterLights entirely. Runs via stl::detour_thunk;
	// obtains all inputs from game globals.

	// Lightweight per-frame candidate entry used during scheduling.
	//
	// After the validation pass, exactly one of {chosen, excess, invalid}
	// is true (or none if it's the sun, which is processed separately).
	struct CandidateLight
	{
		RE::BSShadowLight* light{ nullptr };
		double score{ 0.0 };
		bool sun{ false };
		bool chosen{ false };         // valid + within ShadowLightCount budget
		bool excess{ false };         // valid but over budget (convert or disable)
		bool belowFloor{ false };     // on-screen impact below ShadowImpactFloor
		bool invalid{ false };        // shorthand: invalidCamera || invalidPortal
		bool invalidCamera{ false };  // UpdateCamera returned false -- shorthand for
									  // branches that don't care which sub-reason
		bool invalidPortal{ false };  // portal cull: light's cell not visible from
									  // camera's cell. Must DisableLight; converting
									  // routes through cluster lighting which has no
									  // portal awareness and would bleed through walls.

		// Sub-reasons for invalidCamera, exclusive: hidden NiLight; else lodDimmer == 0.0f
		// (past the shadow distance, still lights the scene -> ConvertLight resets lodDimmer
		// so cluster lighting picks it up); else the sphere missed the frustum.
		bool invalidFrustum{ false };  // BSMultiBoundSphere::WithinFrustum / cone-frustum cull
		bool invalidLod{ false };      // engine's shadow-distance test zeroed lodDimmer
		bool invalidHidden{ false };   // NiLight flagged hidden

		// UpdateCamera failed but the exit streak hasn't matured and the light
		// held a slot last frame: keep slot/tile, skip redraw, stay `chosen`.
		bool cameraHold{ false };

		/// Past ShadowLightCount but keeping its slot while its shadow fades out: `chosen`, never redrawn, not counted as chosen.
		bool fadingOut{ false };

		/// Raw UpdateCamera failure, true for held lights too (invalidCamera is not).
		bool updateCameraFailed{ false };

		/// Reaches the player: ranked ahead of every other candidate.
		bool playerProtected{ false };
	};

	/// Q1: independent sphere-vs-frustum test, compared against the engine's
	/// frustrumCull flag, not SCM's own verdict (lags by kCameraExitStreak
	/// frames on purpose). Only "engine kept a sphere-out light" is a defect.
	static void AuditFrustumCull(const CandidateLight& c, RE::NiCamera* camera)
	{
		auto* ni = c.light->light.get();
		if (!ni)
			return;
		// Scaled world radius: testing the unscaled radius manufactures
		// suspects out of nothing for a light parented to a scaled NiNode.
		const float scale = ni->world.scale;
		const float radius = ni->GetLightRuntimeData().radius.x * scale;
		if (!(radius > 0.0f))
			return;  // directional or degenerate: a sphere test on it is meaningless
		s_schedDiag.frustum_audit_candidates++;

		if (camera->PointInFrustum(ni->world.translate, radius * kFrustumAuditMargin) ||
			c.light->frustrumCull != 0) {
			s_frustumSuspectStreak.erase(c.light);
			return;
		}
		s_schedDiag.frustum_audit_kept_out++;
		PruneIfOversized(s_frustumSuspectStreak, 512);
		const uint32_t frames = ++s_frustumSuspectStreak[c.light];
		if (frames < kFrustumAuditStreak)
			return;
		s_schedDiag.frustum_audit_suspects++;
		if (frames != kFrustumAuditStreak)
			return;  // one line per suspect episode, not per frame

		const int32_t slot = GetShadowSlot(c.light);
		const uint32_t demandMax = (slot >= 0 && static_cast<uint32_t>(slot) < kMaxShadowDemandSlots) ?
		                               s_shadowDemand.maxLatest[slot] :
		                               0u;
		const auto cp = camera->world.translate;
		const auto lp = ni->world.translate;
		const float dist = std::sqrt((lp.x - cp.x) * (lp.x - cp.x) + (lp.y - cp.y) * (lp.y - cp.y) +
									 (lp.z - cp.z) * (lp.z - cp.z));
		logger::info("[SCM]       [suspect] light={:#x} name={} r={:.1f} scale={:.3f} centerDist={:.1f} frames={} demandMax={}",
			reinterpret_cast<uintptr_t>(c.light), ni->name.c_str(), radius, scale, dist, frames, demandMax);
	}

	// Why a candidate was demoted/disabled this frame, captured from the validation
	// flags so the shadow table can explain each "Conv" row. Populated in the
	// candidate tally loop (the flags are computed regardless); read only when the
	// debug table is open, so no runtime cost in normal play.
	enum class ConvertReason : uint8_t
	{
		None,
		Portal,           // not reachable through the visible portal graph
		FrustumDistance,  // off-screen or beyond the shadow-cull distance (frustrumCull)
		LodFaded,         // past the light's LOD fade distance (lodDimmer == 0)
		Excess,           // ranked below the shadow-caster budget
		CameraOther,      // UpdateCamera rejected it for some other reason
	};
	static std::unordered_map<uintptr_t, ConvertReason> s_convertReason;

	// Headless scheduling-diagnostics snapshot (devbench `inspect kind=llfshadows`).
	// The scheduler fills s_schedSnapshot under the mutex at pass end; RequestSchedSnapshot
	// reads it under the same mutex. s_schedDumpFrames latches a short window of passes
	// so polling returns fresh data even while the menu is closed.
	static std::mutex s_schedSnapshotMutex;
	static SchedSnapshot s_schedSnapshot;
	static std::atomic<int> s_schedDumpFrames{ 0 };

	const char* SchedReasonName(uint8_t a_reason)
	{
		switch (static_cast<ConvertReason>(a_reason)) {
		case ConvertReason::Portal:
			return "portal";
		case ConvertReason::FrustumDistance:
			return "frustum";
		case ConvertReason::LodFaded:
			return "lod";
		case ConvertReason::Excess:
			return "excess";
		case ConvertReason::CameraOther:
			return "other";
		default:
			return "none";
		}
	}

	SchedSnapshot RequestSchedSnapshot()
	{
		// Prime ~2s of scheduling passes so repeated polls return fresh data even with
		// the menu closed; hand back the latest snapshot under the lock.
		s_schedDumpFrames.store(120, std::memory_order_relaxed);
		std::scoped_lock lock(s_schedSnapshotMutex);
		return s_schedSnapshot;
	}

	const char* ConvertReasonText(uintptr_t a_key)
	{
		auto it = s_convertReason.find(a_key);
		if (it == s_convertReason.end())
			return nullptr;
		switch (it->second) {
		case ConvertReason::Portal:
			return T(TKEY("conv_reason_portal"), "Reason: portal-culled -- the light's room isn't reachable through the visible portal graph.");
		case ConvertReason::FrustumDistance:
			return T(TKEY("conv_reason_frustum"), "Reason: frustum/distance-culled -- off-screen, or beyond the shadow-cull distance.");
		case ConvertReason::LodFaded:
			return T(TKEY("conv_reason_lod"), "Reason: LOD-faded -- past the light's LOD fade-out distance.");
		case ConvertReason::Excess:
			return T(TKEY("conv_reason_excess"), "Reason: excess -- ranked below the shadow-caster budget.");
		case ConvertReason::CameraOther:
			return T(TKEY("conv_reason_misc"), "Reason: rejected by the engine visibility test.");
		default:
			return nullptr;
		}
	}

	// Explicitly resets s_currentCullLight/s_cullPassMode rather than trusting the
	// RAII guard: MSVC doesn't guarantee destructors run during SEH-caught
	// propagation without /EHa; a left-unreset cull light filters every walk after.
	static void LogShadowSehCatch(RE::BSShadowLight* a_light = nullptr)
	{
		SetCurrentCullLight(nullptr);
		s_cullPassMode.store(static_cast<int>(CasterPass::All), std::memory_order_relaxed);
		static std::atomic<int> n{ 0 };
		if (n.fetch_add(1, std::memory_order_relaxed) < 20)
			logger::warn("[SCM] SEH caught AV in shadow-light usability scan (probe missed); skipping light. light={:#x}",
				reinterpret_cast<uintptr_t>(a_light));
	}

	// SEH backstop in its own function (no C++ unwinding objects) so MSVC accepts
	// __try. Returns false (unusable) on any access violation.
	template <class Fn>
	static bool SafeUsable(Fn&& a_fn, RE::BSShadowLight* a_light)
	{
		__try {
			return a_fn(a_light);
		} __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
			LogShadowSehCatch(a_light);
			return false;
		}
	}

	static std::unordered_map<uintptr_t, float> s_originPinDrift;

	/// Per-light warp gate: `active` is the current decision, `belowStreak` the consecutive
	/// sub-threshold seeds that will eventually latch it off.
	struct WarpGateState
	{
		bool active = true;
		uint32_t belowStreak = 0;
	};
	static std::unordered_map<uintptr_t, WarpGateState> s_warpGate;
	static std::atomic<uint32_t> s_warpsRun{ 0 };
	static std::atomic<uint32_t> s_warpsSkippedSubPixel{ 0 };
	static std::atomic<uint32_t> s_warpsSkippedOffscreen{ 0 };
	static std::atomic<uint32_t> s_warpsSkippedNoDemand{ 0 };

	int GetFlickerMode()
	{
		return static_cast<int>(s_settings.FlickerShadowMode);
	}
	bool GetOriginPinState(uintptr_t lightKey, float& driftUnitsOut)
	{
		const auto it = s_originPinDrift.find(lightKey);
		if (it == s_originPinDrift.end())
			return false;
		driftUnitsOut = it->second;
		return true;
	}

	/// True when the light's shadow camera should keep its bake pose this frame: the cached
	/// static depth is valid and the live pose is within tolerance, so static and dynamic
	/// layers share one origin while shading still uses the live light.
	static bool ShouldPinShadowOrigin(RE::BSShadowLight* light, std::uint32_t slot)
	{
		bool pin = false;
		float drift = 0.0f;
		if (TolerantSplit()) {
			if (const auto it = s_splitState.find(light); it != s_splitState.end()) {
				std::uint64_t bakedHash = 0;
				bool staticValid = false;
				if (GetSlotStaticState(static_cast<int32_t>(slot), bakedHash, staticValid) &&
					SplitDynamicOnlyEligible(light, it->second, staticValid)) {
					pin = true;
					if (auto* ni = light->light.get())
						drift = std::sqrt(ShadowOrigin(ni).GetSquaredDistance(it->second.bakePos));
				}
			}
		}
		const auto key = reinterpret_cast<uintptr_t>(light);
		if (pin)
			s_originPinDrift[key] = drift;
		else
			s_originPinDrift.erase(key);
		return pin && GetFlickerMode() == 1;
	}

	static bool WarpIsVisible(RE::BSShadowLight* light, const SplitState& st, int32_t slot, bool beyondCopy);

	/// Seeds the live tile with the cached static depth: reprojected to the live origin in the
	/// warped flicker mode, otherwise copied (rescaled for radius drift). True when reprojected.
	static bool SeedLiveTileFromStatic(int32_t slot, RE::BSShadowLight* light, const SplitState& st)
	{
		if (TolerantSplit() && GetFlickerMode() == static_cast<int>(FlickerShadowModeEnum::Warped) && st.bakeInvProjValid && light->GetIsParabolicLight() &&
			WarpIsVisible(light, st, slot, BakeBeyondCopyTolerance(light, st))) {
			const auto* ni = light->light.get();
			RE::NiPoint3 livePos;
			if (ni && GetShadowCameraPos(light, livePos)) {
				// The engine writes the light's own matrix only as it draws the map: here that one still has the last redraw's pose.
				const auto moved = livePos - st.bakeCameraPos;
				float liveProj[16];
				MoveLightProjection(st.bakeProj, moved.x, moved.y, moved.z, liveProj);
				if (WarpStaticTileToLive(slot, st.bakeInvProj, liveProj, st.bakeRadius, ni->GetLightRuntimeData().radius.x, light->shadowMapCount == 2 ? 2u : 1u))
					return true;
			}
		}
		CopyStaticTileToLive(slot, StaticDepthScale(light, st));
		return false;
	}

	// Run UpdateCamera + EnableLight + the validity scan in one SEH region: EnableLight can read a
	// freed light and corrupt accumLightSlot/bounds, AV'ing here; catching it skips the light (the
	// per-frame accumLightSlot reset recovers). __declspec(noinline) is load-bearing -- inlining
	// dissolves the __except. No C++ unwinding objects in this frame (MSVC __try).
	template <class UsableFn>
	__declspec(noinline) static bool SafeEnableAndValidate(LightEntry& e, RE::NiCamera* a_camera,
		RE::ShadowSceneNode* a_ssn, std::uint32_t a_slot, bool a_pinOrigin, UsableFn&& a_isUsable)
	{
		RE::NiAVObject* facedNode = nullptr;
		RE::NiMatrix3 facedRotate{};
		RE::NiPoint3 facedTranslate{};
		__try {
			// UpdateCamera copies the light pose into the shadow camera only while dynamic is set.
			const bool wasDynamic = e.Light->dynamic;
			if (a_pinOrigin)
				e.Light->dynamic = false;
			const auto* carrier = CarrierBody(e.Light);
			if (auto* node = e.Light->light.get(); node && (carrier || ShadowOrigin(node) != node->world.translate)) {
				facedRotate = node->world.rotate;
				facedTranslate = node->world.translate;
				node->IncRefCount();
				facedNode = node;
			}
			WithCarrierFacing(e.Light, carrier, [&] { return e.Light->UpdateCamera(a_camera); });
			e.Light->dynamic = wasDynamic;
			EnableLight(e.Light, a_camera, a_ssn, a_slot, carrier);
			const bool usable = e.Light && a_isUsable(e.Light);
			if (facedNode)
				facedNode->DecRefCount();
			return usable;
		} __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
			// SEH skips WithCarrierFacing's scope_exit destructor; the extra ref keeps the node alive for this restore.
			RestoreMoverWalkRoots();
			if (facedNode) {
				facedNode->world.rotate = facedRotate;
				facedNode->world.translate = facedTranslate;
				facedNode->DecRefCount();
			}
			LogShadowSehCatch(e.Light);
			return false;
		}
	}

	/// The engine can meet a freed light in here, as in SafeEnableAndValidate: the fault skips this light alone.
	__declspec(noinline) static void SafeFile(RE::BSShadowLight* light, RE::ShadowSceneNode* ssn)
	{
		__try {
			GameEnableLight(ssn, light);
		} __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
			LogShadowSehCatch(light);
		}
	}

	/// The engine files a light under its rooms only as it adds or enables it, never while it is hidden or faded out, so a refused light
	/// that moved or was shown since would stay refused in every room it reaches.
	static void RefileRefusedLight(RE::BSShadowLight* light, RE::ShadowSceneNode* ssn)
	{
		const EnableInputs now = CaptureEnableInputs(light, ssn);
		if (now.hidden || now.fade <= kFadeOnThreshold)
			return;
		const std::uint32_t frame = globals::state ? globals::state->frameCountAtomic.load(std::memory_order_relaxed) : 0u;
		const auto [it, added] = s_refusedLights.try_emplace(light);
		auto& last = it->second;
		// An entry from before the last frame is a light that was in view since, or another one at its address.
		if (added || frame - last.refusedFrame > 1)
			last = { .waitFrame = frame };
		last.refusedFrame = frame;
		const bool changed = last.filed && (last.filed->translate != now.translate || !EnableInputsEquivalent(*last.filed, now));
		if (!RefilesRefusedLight(last.filed.has_value(), changed, frame - last.waitFrame, ReEnableInterval(light), kConvertReEnableRefreshFrames))
			return;
		last.filed = now;
		last.waitFrame = frame;
		ZoneNamedN(zRefile, "SCM::Engine::RefileRefusedLight", true);
		SafeFile(light, ssn);
	}

	static bool PrepareSunAccumulate(RE::BSShadowLight* sun)
	{
		const AccumulateRecord current{ globals::state->frameCountAtomic.load(std::memory_order_relaxed), 0, sun->light.get() };
		s_accumulatedSun = sun;
		const auto [it, inserted] = s_lightAccumFrame.try_emplace(sun, current);
		if (!inserted) {
			if (IsAccumulateUnrendered(sun, it->second) && !ClearStaleAccumulatedPasses(sun))
				return false;
			it->second = current;
		}
		return true;
	}

	static RE::BSShadowLight* SetupSunLight(RE::ShadowSceneNode* ssn)
	{
		ZoneScopedN("SCM::Scheduler::SetupSun");
		RE::BSShadowLight* sunLight = nullptr;
		// ---- Sun / directional light ----
		if (!GetSunBool2()) {
			auto* sun = ssn->GetRuntimeData().sunShadowDirLight;
			if (sun && PrepareSunAccumulate(sun)) {
				uint8_t vrFlag = globals::game::isVR ? static_cast<uint8_t>(RE::BSShaderManager::IsSunShadowUpdateDue()) + 1 : 0;
				SetSunCullCameras(sun);
				sun->Accumulate(*GetAccumLightSlot(), 0, nullptr, vrFlag);

				if (sun->lensFlareData && !globals::game::isVR)
					GameApplyLensFlare(sun);

				if (globals::game::isVR && !GetVRAccumFirst()) {
					sun->StepShadowAccumulators();
					sun->ClearShadowAccumulators();
				}

				sunLight = sun;
			}
		}
		return sunLight;
	}

	static void ScrubFocusShadowFlags(RE::ShadowSceneNode* ssn)
	{
		ZoneScopedN("SCM::Scheduler::ScrubFocus");
		// Unconditionally clear drawFocusShadows: a stale flag sends
		// BSShadowDirectionalLight/ParabolicLight::Render into focus rendering with
		// unallocated accumulators and CTDs without a crashlog.
		for (auto& sp : ssn->GetRuntimeData().activeShadowLights) {
			if (auto* l = sp.get())
				ShadowField(l, drawFocusShadows) = false;
		}
		if (auto* sun2 = ssn->GetRuntimeData().sunShadowDirLight)
			ShadowField(sun2, drawFocusShadows) = false;
	}

	static void ScoreShadowCandidates(RE::ShadowSceneNode* ssn, RE::NiCamera* camera,
		RE::BSShadowLight* sunLight, std::vector<CandidateLight>& candidates)
	{
		{
			ZoneScopedN("SCM::ScoreCandidates");
			SetupSceneFormula(camera);

			candidates.clear();
			s_cameraHold.clear();
			ClearBelowFloor();
			candidates.reserve(ssn->GetRuntimeData().activeShadowLights.size());

			int32_t tmpIndex = 0;
			for (auto& sp : ssn->GetRuntimeData().activeShadowLights) {
				auto* l = sp.get();
				if (!l || l == sunLight)
					continue;
				// Promoted lights are allocated non-zeroed; their descriptor pool-slots stay
				// garbage until init. EnableLight only inits lights that win a render slot, so
				// init here (once) -- this is the type-safe BSShadowLight source -- to cover a
				// promoted light added but never enabled before teardown reads it.
				if (s_settings.ShadowLightCount > 4) {
					if (auto* ni = l->light.get(); ni) {
						ZoneScopedN("SCM::ScoreCandidates::PromotedInit");
						std::scoped_lock lk(s_shadowConvertMutex);
						if (s_shadowConvert.contains(ni) && !s_shadowConvertDescriptorInited.contains(ni)) {
							InitPromotedDescriptorSlots(l);
							s_shadowConvertDescriptorInited.insert(ni);
						}
					}
				}
				auto& c = candidates.emplace_back();
				c.light = l;
				c.sun = false;
				c.playerProtected = ShadowsPlayer(l);
				float impact = 1.0f;
				{
					ZoneScopedN("SCM::ScoreCandidates::LightScore");
					c.score = CalculateLightScore(l, camera, tmpIndex++,
						s_settings.ShadowImpactFloor > 0.0f ? &impact : nullptr);
				}
				if (s_settings.ShadowImpactFloor > 0.0f && impact < s_settings.ShadowImpactFloor) {
					// Exit hysteresis, own consecutive-count gate (unlike the recency-based
					// s_lastValidFrame above): a light must fail 15 consecutive frames
					// before dropping, or it flaps its atlas slot on every dip.
					PruneIfOversized(s_belowFloorStreak, 512);
					if (++s_belowFloorStreak[l] >= 15) {
						c.belowFloor = true;
						AddBelowFloor(reinterpret_cast<uintptr_t>(l));
					}
				} else {
					s_belowFloorStreak.erase(l);
				}
			}
#ifdef TRACY_ENABLE
			char buf[32];
			const int n = snprintf(buf, sizeof(buf), "candidates=%zu", candidates.size());
			if (n > 0)
				ZoneText(buf, static_cast<size_t>(n));
#endif
		}

		// Drop tracking entries whose NiLight left activeShadowLights -- pointer membership
		// only, never deref a freed light. This is the only safe cleanup: ResetSession can't
		// wipe (deferred, races the new cell's promotions) and bulk ClearLightArrays bypasses
		// the per-light erase, so without it promoted lights leak in and read as native.
		{
			ZoneScopedN("SCM::ScoreCandidates::PromotedCleanup");
			std::scoped_lock lk(s_shadowConvertMutex);
			if (!s_shadowConvert.empty() || !s_shadowConvertDescriptorInited.empty()) {
				static std::vector<RE::NiLight*> liveNi;
				liveNi.clear();
				for (auto& c : candidates)
					if (auto* ni = c.light->light.get())
						liveNi.push_back(ni);
				std::sort(liveNi.begin(), liveNi.end());
				const auto isLive = [&](RE::NiLight* ni) { return std::binary_search(liveNi.begin(), liveNi.end(), ni); };
				std::erase_if(s_shadowConvert, [&](RE::NiLight* ni) { return !isLive(ni); });
				std::erase_if(s_shadowConvertDescriptorInited, [&](RE::NiLight* ni) { return !isLive(ni); });
			}
		}

		// Prune split state for departed lights: pointer keys recycle, and a new
		// light inheriting a stale splitExcluded latch renders full forever.
		// Threshold avoids churning state for gate-flapping lights in small scenes.
		if (s_splitState.size() > 128) {
			static std::vector<RE::BSShadowLight*> liveLights;
			liveLights.clear();
			for (auto& c : candidates)
				liveLights.push_back(c.light);
			std::sort(liveLights.begin(), liveLights.end());
			std::erase_if(s_splitState, [&](const auto& kv) { return !std::binary_search(liveLights.begin(), liveLights.end(), kv.first); });
		}

		// Apply debug pins: bias scoring so pinned-shadow lights sort to the top
		// (forced chosen) and pinned-convert lights to the bottom (forced excess).
		// Pin sets are exclusive; a stale entry in both defers to pin-shadow.
		for (auto& c : candidates) {
			auto key = reinterpret_cast<uintptr_t>(c.light);
			if (s_pinShadow.count(key))
				c.score += 1e15;
			else if (s_pinConvert.count(key))
				c.score -= 1e15;
		}

		// Sort descending by score; sun always first. Deterministic tiebreak on exact
		// ties (e.g. symmetric braziers): std::sort isn't stable, so an unstable tie
		// flips which fixture claims a free slot first, producing visible flicker.
		ZoneScopedN("SCM::ScoreCandidates::Sort");
		std::sort(candidates.begin(), candidates.end(),
			[](const CandidateLight& a, const CandidateLight& b) {
				if (a.sun != b.sun)
					return a.sun;
				if (a.playerProtected != b.playerProtected)
					return a.playerProtected;
				if (a.score != b.score)
					return a.score > b.score;
				return reinterpret_cast<uintptr_t>(a.light) < reinterpret_cast<uintptr_t>(b.light);
			});
	}

	/// Latest per-candidate visibility audit, refilled only while diagnostics are wanted.
	static std::vector<SchedSnapshot::LightVisibility> s_visAudit;

	static Util::WorldCameraData s_worldCamera;
	static bool s_hasWorldCamera = false;

	/// Tests a sphere against the four side planes and the eye plane of every eye's view-projection,
	/// independent of the engine's own frustum flag. `centre` is world space.
	static bool OwnSphereInFrustum(const RE::NiPoint3& centre, float radius, float& nearestEyeDistance)
	{
		if (!s_hasWorldCamera) {
			nearestEyeDistance = 0.0f;
			return true;
		}
		const int eyes = Util::EyeCount();
		bool inside = false;
		nearestEyeDistance = FLT_MAX;
		for (int eye = 0; eye < eyes; ++eye) {
			const auto& view = s_worldCamera.eyes[eye];
			const auto rel = centre - view.posAdjust;
			nearestEyeDistance = std::min(nearestEyeDistance, std::sqrt(rel.x * rel.x + rel.y * rel.y + rel.z * rel.z));
			const auto& m = view.viewProjUnjittered;
			bool eyeInside = true;
			for (int side = 0; side < 5 && eyeInside; ++side) {
				const int axis = side >> 1;
				const float sign = (side & 1) ? -1.0f : 1.0f;
				const float axisScale = side < 4 ? sign : 0.0f;
				const float px = m.m[3][0] + axisScale * m.m[axis][0];
				const float py = m.m[3][1] + axisScale * m.m[axis][1];
				const float pz = m.m[3][2] + axisScale * m.m[axis][2];
				const float pw = m.m[3][3] + axisScale * m.m[axis][3];
				const float len = std::sqrt(px * px + py * py + pz * pz);
				if (len <= 0.0f)
					continue;
				if ((px * rel.x + py * rel.y + pz * rel.z + pw) / len < -radius)
					eyeInside = false;
			}
			inside = inside || eyeInside;
		}
		return inside;
	}

	/// True when reprojecting the cached static tile would move the light's shadow edge by
	/// more than a pixel on screen and the tile is seen; always past the copy tolerance.
	static bool WarpIsVisible(RE::BSShadowLight* light, const SplitState& st, int32_t slot, bool beyondCopy)
	{
		if (!s_settings.WarpVisibilityGate)
			return true;
		if (!beyondCopy && s_settings.WarpZeroDemandSkip && slot >= 0 && slot < s_lights.Size && DemandSampleUsable()) {
			const auto& entry = s_lights.Lights[slot];
			const int32_t demandSlot = DemandSlotFor(entry);
			if (entry.Light == light && demandSlot >= 0 && s_shadowDemand.maxLatest[demandSlot] <= kDemandUntouchedMaxRaw &&
				entry.untouchedSamples >= kWarpZeroDemandSamples) {
				s_warpsSkippedNoDemand.fetch_add(1, std::memory_order_relaxed);
				return false;
			}
		}
		auto* ni = light->light.get();
		if (!ni)
			return true;
		const float drift = std::sqrt(ShadowOrigin(ni).GetSquaredDistance(st.bakePos));
		const float radius = ni->GetLightRuntimeData().radius.x;
		float nearestEyeDistance = 0.0f;
		if (!OwnSphereInFrustum(ni->world.translate, radius, nearestEyeDistance) && !beyondCopy) {
			s_warpsSkippedOffscreen.fetch_add(1, std::memory_order_relaxed);
			s_warpGate.erase(reinterpret_cast<uintptr_t>(light));
			return false;
		}
		// The nearest lit receiver lies at the sphere's near point, the worst-case displacement.
		const float d = std::max(nearestEyeDistance - radius, kWarpNearClampUnits);
		const int eyes = Util::EyeCount();
		const float eyeWidthPx = globals::state->screenSize.x / static_cast<float>(eyes);
		float edgeErrPx = 0.0f;
		for (int eye = 0; eye < eyes; ++eye) {
			const float focalPx = 0.5f * eyeWidthPx * std::abs(globals::game::frameBufferCached.GetCameraProjUnjittered(eye)._11);
			edgeErrPx = std::max(edgeErrPx, WarpEdgeShiftPx(drift, radius, kWarpNearOccluderUnits, focalPx, d));
		}
		auto& gate = s_warpGate[reinterpret_cast<uintptr_t>(light)];
		if (beyondCopy || edgeErrPx > kWarpEdgeErrOnPx) {
			gate.active = true;
			gate.belowStreak = 0;
		} else if (edgeErrPx < kWarpEdgeErrOffPx) {
			++gate.belowStreak;
			if (gate.belowStreak >= kWarpOffFrames)
				gate.active = false;
		} else {
			gate.belowStreak = 0;
		}
		if (!gate.active) {
			s_warpsSkippedSubPixel.fetch_add(1, std::memory_order_relaxed);
			return false;
		}
		s_warpsRun.fetch_add(1, std::memory_order_relaxed);
		return true;
	}

	/// Starts or continues the fade-out of a light that fell outside the shadow count; true while it keeps its slot to fade.
	/// Spot lights take no fade in the shader, so they give their slot up at once.
	static bool HoldForFadeOut(RE::BSShadowLight* a_light)
	{
		const int32_t slot = GetShadowSlot(a_light);
		if (slot < 0 || slot >= s_lights.Size || s_lights.Lights[slot].Light != a_light || a_light->GetIsFrustumLight())
			return false;
		auto& entry = s_lights.Lights[slot];
		const double now = Util::GetNowSecs();
		if (entry.ReleaseStartSeconds < 0.0)
			entry.ReleaseStartSeconds = now;
		return now - entry.ReleaseStartSeconds < kShadowFadeOutSeconds;
	}

	/// A leaving light chosen again fades back in from where its fade-out had reached.
	static void ResumeAfterRelease(RE::BSShadowLight* a_light)
	{
		const int32_t slot = GetShadowSlot(a_light);
		if (slot < 0 || slot >= s_lights.Size || s_lights.Lights[slot].Light != a_light)
			return;
		auto& entry = s_lights.Lights[slot];
		if (entry.ReleaseStartSeconds < 0.0)
			return;
		const float shown = GetShadowFadeAlpha(slot);
		entry.ReleaseStartSeconds = -1.0;
		entry.FadeStartSeconds = ResumedFadeStart(Util::GetNowSecs(), shown, kShadowFadeInSeconds);
	}

	static void ValidateCandidates(RE::NiCamera* camera, bool wantDiag, std::vector<CandidateLight>& candidates)
	{
		// ---- Validation pass (no game mutations) ----
		// Splitting validation from mutation defers state changes to a single
		// atomic loop later, avoiding a dangling-pointer window where an earlier
		// phase's mutation invalidates raw pointers held in s_lights[].
		auto& globalCullingProcesses = RE::BSGeometryListCullingProcess::GetGlobalCullingProcesses();
		RE::BSCullingProcess* globalCull = globalCullingProcesses.empty() ? nullptr : globalCullingProcesses.front();

		int wantCount = 0;
		const auto seat = [&wantCount](CandidateLight& c, bool inView = true) {
			// Impact floor: a below-floor light converts to a non-shadow light
			// (keeps diffuse via clusters, drops redraw), same path as over-budget.
			if (c.belowFloor) {
				c.excess = true;
			} else if (wantCount < s_settings.ShadowLightCount) {
				c.chosen = true;
				wantCount++;
				ResumeAfterRelease(c.light);
			} else if (inView && s_settings.FadeShadowSwaps && HoldForFadeOut(c.light)) {
				// Kept past the count while it fades out; the newcomer finds no free slot until then.
				c.chosen = true;
				c.fadingOut = true;
			} else {
				c.excess = true;
			}
		};
		// Lights the camera has left are seated after every light still in view, so turning back never waits out their hold.
		static std::vector<CandidateLight*> heldOffView;
		heldOffView.clear();

		// Per-candidate UpdateCamera vfunc + portal-graph visibility walk
		// + chosen/excess tagging. Captured separately so memoization or
		// caching of UpdateCamera/portal verdicts can be measured.
		{
			ZoneNamedN(zoneCandVal, "SCM::CandidateValidation", true);
			// Non-VR only: the engine culls against two frustums there, so a
			// single-sphere-vs-frustum verdict there is uninterpretable.
			const bool auditFrustum = s_shadowDemand.instrumentation && !globals::game::isVR;
			for (auto& c : candidates) {
				auto* l = c.light;
				// Unconditional, ahead of every gate: run it inside the UpdateCamera
				// failure branch and a light the engine KEPT never reaches it,
				// making the one informative quadrant unreachable.
				if (auditFrustum)
					AuditFrustumCull(c, camera);
				// frustrumCull != 0 does NOT mean geometrically off-screen --
				// BSShadowParabolicLight also sets it for a shadow-distance LOD test.
				bool cameraValid;
				{
					ZoneScopedN("SCM::CandidateValidation::UpdateCamera");
					// A pinned light keeps its bake pose here too, or the pin is undone before enable.
					const std::int32_t pinSlot = TolerantSplit() ? GetShadowSlot(l) : -1;
					const bool pinNow = pinSlot >= 0 && ShouldPinShadowOrigin(l, static_cast<std::uint32_t>(pinSlot));
					const bool wasDynamic = l->dynamic;
					if (pinNow)
						l->dynamic = false;
					cameraValid = WithCarrierFacing(l, CarrierBody(l), [&] { return l->UpdateCamera(camera); });
					l->dynamic = wasDynamic;
				}
				c.updateCameraFailed = !cameraValid;
				if (!cameraValid) {
					// Exit hysteresis: honor invalid only after kCameraExitStreak frames.
					// Age-prune (not PruneIfOversized): a missing entry means
					// never-valid, so only drop entries past the exit-streak window.
					if (s_lastValidFrame.size() > 512) {
						const int32_t pruneNow = *globals::game::frameCounter;
						std::erase_if(s_lastValidFrame, [pruneNow](const auto& kv) {
							return (pruneNow - kv.second) >= static_cast<int32_t>(kCameraExitStreak);
						});
					}
					// Capture BEFORE the restore below overwrites lodDimmer, else
					// invalidLod always reads false and its UI reason goes dead.
					const bool lodFadedNow = (l->lodDimmer == 0.0f);
					const auto* nilightNow = l->light.get();
					const bool hiddenNow = !nilightNow || nilightNow->GetFlags().any(RE::NiAVObject::Flag::kHidden);
					// UpdateCamera's LOD sub-test can zero lodDimmer even on a held frame;
					// without restoring it, addShadowLight's fade*=lodDimmer would render
					// a held light at zero intensity despite keeping its slot.
					RestoreZeroedLodDimmer(l);
					const auto lastValidIt = s_lastValidFrame.find(l);
					const int32_t nowFrame = *globals::game::frameCounter;
					// No entry at all means this light has NEVER passed UpdateCamera --
					// must not claim chosen/budget status on its very first candidate frame.
					const bool recentlyValid = lastValidIt != s_lastValidFrame.end() &&
					                           (nowFrame - lastValidIt->second) <
					                               static_cast<int32_t>(kCameraExitStreak);
					// UpdateCamera sets both shadow cameras before its frustum test, which a flickering radius grazing the view edge
					// flips; an omni light our own sphere test still sees stays a visible light and keeps redrawing.
					float edgeEyeDistance = 0.0f;
					const bool edgeKept = EdgeKeepsLight(recentlyValid, hiddenNow, lodFadedNow, l->GetIsFrustumLight()) &&
					                      OwnSphereInFrustum(nilightNow->world.translate, nilightNow->GetLightRuntimeData().radius.x * nilightNow->world.scale, edgeEyeDistance);
					if (edgeKept) {
						lastValidIt->second = nowFrame;
					} else if (recentlyValid) {
						c.cameraHold = true;
						s_cameraHold.insert(l);
						float eyeDistance = 0.0f;
						const bool ownInView = !hiddenNow &&
						                       OwnSphereInFrustum(nilightNow->world.translate, nilightNow->GetLightRuntimeData().radius.x, eyeDistance);
						if (HeldLightYields(ownInView, c.playerProtected, hiddenNow)) {
							heldOffView.push_back(&c);
							continue;
						}
					} else {
						c.invalidCamera = true;
						c.invalid = true;
						// UpdateCamera sets frustrumCull to 0xff for every rejection, so it cannot
						// name the cause: hidden skips both tests, the shadow-distance test runs
						// only after the frustum test passed and zeroes lodDimmer.
						c.invalidHidden = hiddenNow;
						c.invalidLod = !hiddenNow && lodFadedNow;
						c.invalidFrustum = !hiddenNow && !lodFadedNow;
						continue;
					}
				} else {
					s_lastValidFrame[l] = *globals::game::frameCounter;
				}
				// No culling process/portal means unconditionally visible. Skip for
				// promoted lights (rebuilt process never room-associates) and held lights.
				ZoneScopedN("SCM::CandidateValidation::Portal");
				auto* cull = (c.cameraHold || IsPromotedLight(l->light.get())) ? nullptr : GetLightCullingProcess(l);
				if (cull) {
					auto* portal = reinterpret_cast<RE::BSPortalGraphEntry*>(cull->portalGraphEntry);
					if (portal) {
						auto* gPortal = globalCull ? reinterpret_cast<RE::BSPortalGraphEntry*>(globalCull->portalGraphEntry) : nullptr;
						if (gPortal && !GamePortalHasSharedVisibility(gPortal, portal)) {
							c.invalidPortal = true;
							c.invalid = true;
							continue;
						}
					}
				}

				seat(c);
			}
			for (auto* held : heldOffView) {
				seat(*held, false);
				// One that found no slot has no shadow left to keep, so its tile may go to the lights in view.
				if (!held->chosen)
					s_cameraHold.erase(held->light);
			}
			// s_cameraHold just finished repopulating -- publish freshness now, not at
			// the earlier clear, so a reader can never observe a generation match
			// against a partially-populated set.
			s_cameraHoldGeneration = s_scheduleGeneration;

			// Tracy candidate breakdown, per-frame, to verify chosen + excess +
			// invalid_camera + invalid_portal == total. Demotion map only fills
			// when wantDiag (menu open / devbench dump) to skip per-frame hash churn.
			if (wantDiag) {
				s_convertReason.clear();
				s_visAudit.clear();
			}
			for (auto& c : candidates) {
				if (wantDiag && !c.sun && c.light) {
					SchedSnapshot::LightVisibility v;
					v.light = reinterpret_cast<uintptr_t>(c.light);
					v.chosen = c.chosen;
					v.engineCulled = c.updateCameraFailed;
					v.frustrumCull = c.light->frustrumCull;
					v.lodDimmer = c.light->lodDimmer;
					v.cameraHold = c.cameraHold;
					v.hidden = c.invalidHidden;
					v.shadowDistanceCulled = c.invalidLod;
					v.frustumCulled = c.invalidFrustum;
					if (const auto* ni = c.light->light.get()) {
						v.name = ni->name.c_str() ? ni->name.c_str() : "";
						const auto rel = ni->world.translate - Util::GetEyePosition(0);
						v.x = rel.x;
						v.y = rel.y;
						v.z = rel.z;
						v.radius = ni->GetLightRuntimeData().radius.x;
						v.ownInFrustum = OwnSphereInFrustum(ni->world.translate, v.radius * ni->world.scale, v.distance);
					}
					s_visAudit.push_back(std::move(v));
				}
				s_schedDiag.candidates_total++;
				if (c.chosen && !c.fadingOut)
					s_schedDiag.candidates_chosen++;
				if (c.excess)
					s_schedDiag.candidates_excess++;
				if (c.playerProtected && !c.invalid) {
					s_schedDiag.player_protected++;
					s_playerProtectedTotal.fetch_add(1, std::memory_order_relaxed);
					if (c.excess) {
						s_schedDiag.player_protected_excess++;
						s_playerProtectedExcessTotal.fetch_add(1, std::memory_order_relaxed);
					}
				}

				// Capture why a non-chosen light is demoted, for the shadow table. Portal
				// wins, then frustum/distance, LOD, excess -- matching branch precedence.
				if (wantDiag && !c.chosen) {
					ConvertReason r = ConvertReason::None;
					if (c.invalidPortal)
						r = ConvertReason::Portal;
					else if (c.invalidFrustum)
						r = ConvertReason::FrustumDistance;
					else if (c.invalidLod)
						r = ConvertReason::LodFaded;
					else if (c.excess)
						r = ConvertReason::Excess;
					else if (c.invalidCamera)
						r = ConvertReason::CameraOther;
					if (r != ConvertReason::None)
						s_convertReason[reinterpret_cast<uintptr_t>(c.light)] = r;
				}
				if (c.invalidCamera)
					s_schedDiag.candidates_invalid_camera++;
				if (c.invalidPortal)
					s_schedDiag.candidates_invalid_portal++;
				// Sub-reason breakdown: a light may be both frustum-out AND LOD-faded,
				// so the sum can exceed candidates_invalid_camera. "other" catches
				// UpdateCamera failures with frustrumCull cleared and lodDimmer > 0.
				if (c.invalidCamera) {
					if (c.invalidFrustum)
						s_schedDiag.candidates_invalid_frustum++;
					if (c.invalidLod)
						s_schedDiag.candidates_invalid_lod++;
					if (!c.invalidFrustum && !c.invalidLod)
						s_schedDiag.candidates_invalid_other++;
				}
			}
		}  // end SCM::CandidateValidation
	}

	/// Sorted active shadow lights plus the sun, in a caller-owned buffer so the
	/// per-frame membership tests binary-search instead of building a hash set.
	static void CollectAliveShadowLights(RE::ShadowSceneNode* ssn, RE::BSShadowLight* sunLight,
		std::vector<RE::BSShadowLight*>& out)
	{
		out.clear();
		auto& alive = ssn->GetRuntimeData().activeShadowLights;
		out.reserve(alive.size() + 1);
		if (sunLight)
			out.push_back(sunLight);
		for (auto& sp : alive)
			if (auto* l = sp.get())
				out.push_back(l);
		std::sort(out.begin(), out.end());
	}

	static void UpdatePoolMembership(RE::ShadowSceneNode* ssn, RE::BSShadowLight* sunLight,
		std::vector<CandidateLight>& candidates)
	{
		// Pool membership update: drop expired pointers, drop unchosen,
		// add newly chosen, sync sun slot.
		{
			ZoneNamedN(zonePoolMem, "SCM::UpdatePoolMembership", true);
			// ---- Sync s_lights (our active pool) ----
			// Drop entries whose pointers are no longer in activeShadowLights (engine
			// may have freed them since last frame), protecting later lookups from
			// dereferencing dangling pointers.
			static std::vector<RE::BSShadowLight*> aliveSet;
			CollectAliveShadowLights(ssn, sunLight, aliveSet);
			for (int i = 0; i < s_lights.Size; i++) {
				if (!s_lights.Lights[i].Light)
					continue;
				if (!std::binary_search(aliveSet.begin(), aliveSet.end(), s_lights.Lights[i].Light)) {
					s_schedDiag.reconciliation_clears++;
					s_lights.Lights[i].Clear();
				}
			}

			// Sync s_normalConvert: drop entries the engine removed from both active
			// lists (bulk cell-teardown bypasses Hook_ConvertLights_Remove), plus
			// functionally-dead ones (fade=0/lodDimmer=0/null) GameEnableLight never deactivates.
			if (ConvertedLightCount() > 0) {
				static std::vector<RE::BSLight*> normalAlive;
				normalAlive.clear();
				normalAlive.reserve(aliveSet.size() + ssn->GetRuntimeData().activeLights.size());
				for (auto* p : aliveSet)
					normalAlive.push_back(static_cast<RE::BSLight*>(p));
				for (auto& sp : ssn->GetRuntimeData().activeLights)
					if (auto* l = sp.get())
						normalAlive.push_back(l);
				std::sort(normalAlive.begin(), normalAlive.end());

				std::unique_lock convertLock(s_normalConvertMutex);
				const std::size_t before = s_normalConvert.size();
				std::erase_if(s_normalConvert, [&](const ConvertedLight& c) {
					// Tier 1: dangling / engine-removed.
					if (!c.light || !std::binary_search(normalAlive.begin(), normalAlive.end(), static_cast<RE::BSLight*>(c.light)))
						return true;
					// Tier 2: functionally dead. Cheap derefs only -- no
					// virtual calls or extra hash lookups.
					auto* niLight = c.light->light.get();
					if (!niLight)
						return true;
					const auto& rt = niLight->GetLightRuntimeData();
					const float colorSum = rt.diffuse.red + rt.diffuse.green + rt.diffuse.blue;
					if (colorSum * rt.fade <= 1e-4f)
						return true;
					if (rt.radius.x <= 1e-4f)
						return true;
					return false;
				});
				const std::size_t after = s_normalConvert.size();
				if (before != after) {
					static int loggedShrink = 0;
					if (loggedShrink++ < 20 || (before - after) > 32) {
						logger::debug("[SCM] s_normalConvert reconcile: {} -> {} ({} dropped)",
							before, after, before - after);
					}
				}
			}

			// s_lights.Sun is synced after placement, so the point range follows this frame's sun.
			const int32_t pointFirst = sunLight ? 1 : 0;
			const int32_t pointEnd = pointFirst + s_settings.ShadowLightCount;

			// Drop entries no longer chosen. Rank-drift suppression lives in
			// CalculateLightScore's decay term; the slot pool is a dumb container
			// that follows the chosen set. The atomic loop handles ConvertLight/
			// DisableLight for dropped occupants the same frame.
			for (int i = 0; i < s_lights.Size; i++) {
				if (!s_lights.Lights[i].Light)
					continue;
				bool stillChosen = (i == 0 && s_lights.Sun);  // sun slot
				// A light past the point range (count lowered, sun gone) never redraws; drop it to be re-placed.
				if (!stillChosen && i < pointEnd) {
					for (auto& c : candidates) {
						if (c.light == s_lights.Lights[i].Light && c.chosen) {
							stillChosen = true;
							break;
						}
					}
				}
				if (!stillChosen) {
					if (s_lights.Lights[i].ReleaseStartSeconds >= 0.0 && Util::GetNowSecs() - s_lights.Lights[i].ReleaseStartSeconds >= kShadowFadeOutSeconds) {
						if (const auto* ni = s_lights.Lights[i].Light->light.get()) {
							PruneIfOversized(s_fadedOutLights, 1024);
							s_fadedOutLights.insert(ni);
						}
					}
					s_lights.Lights[i].Clear();
				}
			}

			// Two passes: reclaim-by-owner for every chosen light first, then hand
			// fresh slots to whoever's left -- one pass let a higher-ranked light
			// steal a peer's still-orphaned slot before it reclaimed it.
			static std::vector<CandidateLight*> unplaced;
			unplaced.clear();
			for (auto& c : candidates) {
				if (!c.chosen)
					continue;
				bool alreadyIn = false;
				for (int i = 0; i < s_lights.Size && !alreadyIn; i++)
					if (s_lights.Lights[i].Light == c.light)
						alreadyIn = true;
				if (alreadyIn)
					continue;

				// A light returning after a brief eviction (gate flap) reclaims the free
				// slot still holding ITS OWN tile, so content resumes sampling immediately.
				bool reclaimed = false;
				if (auto* ni = c.light->light.get()) {
					const int ownerIdx = FindFreeSlotByOwner(ni);
					// A tile can be parked at any light-free index; reclaim it only inside the point range.
					if (ownerIdx >= pointFirst && ownerIdx < pointEnd && !s_lights.Lights[ownerIdx].Light) {
						s_lights.Lights[ownerIdx].Light = c.light;
						s_lights.Lights[ownerIdx].fadeOnAdmit = s_fadedOutLights.erase(ni) && s_settings.FadeShadowSwaps;
						reclaimed = true;
					}
				}
				if (!reclaimed)
					unplaced.push_back(&c);
			}
			for (auto* cp : unplaced) {
				const int idx = s_lights.FindFreeIndex(true, s_settings.ShadowLightCount, s_settings.ConvertedShadowSlots);
				if (idx < 0)
					continue;
				// Eviction nulls Light* but leaves LightEntry intact as a cache key.
				// Clear at acquire so the new occupant doesn't inherit LastDrawnFrame/
				// lastGeomHash and skip its first render, sampling stale content.
				s_lights.Lights[idx].Clear();
				// Drop the previous occupant's tile from this index: its depth must
				// not be advertised under the new light's projection. Park it at a
				// light-free index when possible so a flapped owner can reclaim it.
				if (!ParkOrphanSlotRecord(idx))
					FreeSlotTile(idx);
				// A fresh occupant may be a recycled pointer; the pointer-keyed
				// EMA/streak/split-state caches aren't cleared by Clear() above, so
				// erase them explicitly or it inherits the previous occupant's state.
				if (const auto lastValidIt = s_lastValidFrame.find(cp->light);
					lastValidIt != s_lastValidFrame.end() && !KeepsLastValidOnAcquire(lastValidIt->second, *globals::game::frameCounter))
					s_lastValidFrame.erase(lastValidIt);
				s_belowFloorStreak.erase(cp->light);
				if (const auto splitIt = s_splitState.find(cp->light); splitIt != s_splitState.end()) {
					RetireSplitBake(splitIt->second);
					s_splitState.erase(splitIt);
				}
				if (auto* ni = cp->light->light.get()) {
					s_lights.Lights[idx].fadeOnAdmit = s_fadedOutLights.erase(ni) && s_settings.FadeShadowSwaps;
					ResetScoreAnchor(ni);
					s_hashRadiusAnchor.erase(ni);
				}
				s_lights.Lights[idx].Light = cp->light;
			}

			// Update sun slot (slot 0).
			if (sunLight) {
				if (s_lights.Lights[0].Light != sunLight) {
					s_lights.Lights[0].Clear();
					s_lights.Lights[0].Light = sunLight;
				}
				s_lights.Sun = true;
			} else {
				// Sun is gone: clear slot 0 only if it was tracking the sun. If
				// Sun was already false, slot 0 holds a regular point light
				// (FindFreeIndex allocates there when Sun=false) -- do not wipe it.
				if (s_lights.Sun)
					s_lights.Lights[0].Clear();
				s_lights.Sun = false;
			}

			// Publish each occupant's score: it also orders the atlas cell budget
			// (within a class band) and drives the redraw curve percentile.
			{
				for (int i = 0; i < s_lights.Size; i++) {
					auto& e = s_lights.Lights[i];
					if (!e.Light)
						continue;
					for (const auto& c : candidates) {
						if (c.light == e.Light) {
							e.lastScore = c.score;
							e.playerProtected = c.playerProtected;
							break;
						}
					}
				}
			}
		}  // end SCM::UpdatePoolMembership
	}

	static double ComputeRedrawBudget()
	{
		double budget = s_settings.RedrawBudgetMs;
		// Frame-time EMA + budget formula evaluation, scoped separately from
		// ScheduleLoop so the once-per-frame cost is visible distinct from per-light cost.
		{
			ZoneNamedN(zoneCompBud, "SCM::ComputeBudget", true);
			// Update frame-time EMA and ring buffer (always, for formula params and UI).
			const float dtMs = *globals::game::deltaTime * 1000.0f;
			s_ftRing[s_ftHead] = dtMs;
			s_ftHead = (s_ftHead + 1) % kFrameWindow;
			if (s_ftCount < kFrameWindow)
				++s_ftCount;
			s_ftEMA = (s_ftCount == 1) ? dtMs : 0.1f * dtMs + 0.9f * s_ftEMA;

			const float target_ms = ComputeFrameTimePercentile90();
			if (s_ftEMA < target_ms)
				s_stableFrames = std::min(s_stableFrames + 1, 45);
			else
				s_stableFrames = 0;

			FormulaHelper::SetParam(kFormulaParam_FrameTime, static_cast<double>(s_ftEMA));
			FormulaHelper::SetParam(kFormulaParam_FrameTarget, static_cast<double>(target_ms));
			FormulaHelper::SetParam(kFormulaParam_StableFrames, static_cast<double>(s_stableFrames));

			// Evaluate the budget for the whole frame.
			//   Manual:  fixed slider value (RedrawBudgetMs).
			//   Formula: user-editable exprtk expression.
			if (s_settings.BudgetMode == BudgetModeEnum::Formula && s_formulaRedrawBudget) {
				// A user formula can divide by zero or take log/sqrt of a negative;
				// static_cast<int32_t> of NaN/inf below is UB, so sanitize here like
				// ShadowFormula.cpp's own score evaluator does.
				const double v = s_formulaRedrawBudget->Calculate();
				budget = std::isfinite(v) ? v : 0.0;
			}
			s_autoBudgetMs = static_cast<float>(budget);
		}  // end SCM::ComputeBudget
		return budget;
	}

	/// Per-frame record of a light demand-skipped ahead of the pending loop,
	/// so its percentile can still be checked against the live pool.
	struct HighPrioritySkip
	{
		LightEntry* entry;
		RE::BSShadowLight* light;
	};

	/// Priority percentile of `score` within `scoreRank` (ascending-sorted
	/// snapshot of every live light's lastScore); 1.0 == highest score.
	static float ScorePercentile(const std::vector<double>& scoreRank, double score)
	{
		if (scoreRank.size() < 2)
			return 1.0f;
		const auto it = std::lower_bound(scoreRank.begin(), scoreRank.end(), score);
		return static_cast<float>(it - scoreRank.begin()) / static_cast<float>(scoreRank.size() - 1);
	}

	/// Due-gate verdict shared by the live admission loop and the Q2 counterfactual
	/// replays so all three traverse the due-gate identically. isFirst is exempt to
	/// match its unconditional admission.
	enum class DueGate
	{
		Eligible,
		Skip,
		Stop
	};

	static DueGate DueGateFor(const LightEntry* e, int32_t now, bool isFirst)
	{
		if (!s_shadowDemand.redrawDueGate || isFirst)
			return DueGate::Eligible;
		// Dirty sorts before clean (ScheduleOrderLess), so once we reach a clean
		// entry nothing after it can be dirty either -- safe to stop.
		if (!e->schedDirty)
			return DueGate::Stop;
		// Skip, not stop: a starved-but-not-yet-due entry must not block a LATER
		// dirty entry that IS due (e.g. tileInvalid-clamped).
		return e->RedrawScore > static_cast<double>(now) ? DueGate::Skip : DueGate::Eligible;
	}

	/// Dirty-first, RedrawScore-ascending order shared by the real admission pass
	/// and the Q2 counterfactual replay so both traverse candidates identically.
	static bool ScheduleOrderLess(uint32_t starvationFloorFrames, const LightEntry* a, const LightEntry* b)
	{
		if (a->playerProtected != b->playerProtected)
			return a->playerProtected;
		if (a->schedDirty != b->schedDirty)
			return a->schedDirty && !b->schedDirty;
		const bool aStarved = a->dirtyStallFrames >= starvationFloorFrames;
		const bool bStarved = b->dirtyStallFrames >= starvationFloorFrames;
		if (aStarved != bStarved)
			return aStarved && !bStarved;
		if (aStarved && a->dirtyStallFrames != b->dirtyStallFrames)
			return a->dirtyStallFrames > b->dirtyStallFrames;
		if (a->RedrawScore != b->RedrawScore)
			return a->RedrawScore < b->RedrawScore;
		if (a->LastDrawnFrame != b->LastDrawnFrame)
			return a->LastDrawnFrame < b->LastDrawnFrame;
		return a->Index < b->Index;
	}

	/// Sorts each live light (excluding the sun) into `pending` or one of
	/// the four skip buckets (held / new / sleep / demand).
	static void ClassifyPendingLights(int32_t now, std::vector<LightEntry*>& pending,
		std::vector<HighPrioritySkip>& highPrioritySkips, std::vector<LightEntry*>& sleepSkips,
		std::vector<LightEntry*>& cameraHoldSkips, std::vector<LightEntry*>& newLightSkips)
	{
		for (int i = 0; i < s_lights.Size; i++) {
			auto& e = s_lights.Lights[i];
			if (!e.Light || e.RedrawFrame)
				continue;
			// Cleared here (not just at the skip sites below) so a light falling
			// through to `pending` reads correctly as "not skipped" for the stall sweep.
			e.skippedThisFrame = false;
			// A held light keeps its tile but must not redraw; skippedThisFrame keeps
			// the stall sweep from accruing against a light that can't act.
			if (s_cameraHold.count(e.Light)) {
				e.skippedThisFrame = true;
				cameraHoldSkips.push_back(&e);
				continue;
			}
			if (e.ReleaseStartSeconds >= 0.0 && !NeedsPose(e)) {
				e.skippedThisFrame = true;
				continue;
			}
			// Honour AllowDrawNewLight: when disabled, brand-new entries wait for the
			// next frame instead of competing for this frame's budget.
			if (DeferNewShadowLight(e.LastDrawnFrame, s_settings.AllowDrawNewLight, e.playerProtected)) {
				newLightSkips.push_back(&e);
				continue;
			}
			// Empty-dynamic sleep: a moverless light with a valid, fresh static bake
			// would redraw an identical tile, so skip entirely and sample the cached tile.
			if (!NeedsPose(e) && SleepSkipEligible(e, i, now)) {
				s_schedDiag.sleep_skips++;
				s_sleepSkipTotal.fetch_add(1, std::memory_order_relaxed);
				e.skippedThisFrame = true;
				e.schedDirty = false;
				sleepSkips.push_back(&e);
				continue;
			}
			// Zero-demand skip, tested after sleep so the two never double-count.
			// schedDirty stays at its last value so a wrongly-skipped truly-dirty
			// light still shows starvation risk; skippedThisFrame freezes the stall counter.
			if (!e.playerProtected && !NeedsPose(e) && DemandSkipEligible(e, i, now)) {
				s_schedDiag.demand_skips++;
				s_demandSkipTotal.fetch_add(1, std::memory_order_relaxed);
				e.skippedThisFrame = true;
				highPrioritySkips.push_back({ &e, e.Light });
				continue;
			}
			s_highPrioritySkipLogged.erase(e.Light);
			pending.push_back(&e);
		}
	}

	/// Debug-logs demand-skipped lights whose score outranks the live pool's
	/// median, then refreshes desiredScale for every skipped entry so none
	/// can hoard a stale-high atlas class while excluded below.
	static void LogAndRefreshSkippedLights(RE::NiCamera* camera, float baseTileTexels,
		const std::vector<double>& scoreRank, const std::vector<HighPrioritySkip>& highPrioritySkips,
		const std::vector<LightEntry*>& sleepSkips, const std::vector<LightEntry*>& cameraHoldSkips,
		const std::vector<LightEntry*>& newLightSkips)
	{
		// Debugging aid: score has no occlusion term, so a high-percentile light
		// reading zero demand is expected, not an error; logged once per episode.
		for (const auto& skip : highPrioritySkips) {
			const float percentile = ScorePercentile(scoreRank, skip.entry->lastScore);
			if (percentile < 0.5f || s_highPrioritySkipLogged.contains(skip.light))
				continue;
			s_highPrioritySkipLogged.insert(skip.light);
			auto* ni = skip.light->light.get();
			const int32_t slot = GetShadowSlot(skip.light);
			const uint32_t demandMax = (slot >= 0 && static_cast<uint32_t>(slot) < kMaxShadowDemandSlots) ?
			                               s_shadowDemand.maxLatest[slot] :
			                               0u;
			const float dist = ni ? std::sqrt(
										(ni->world.translate.x - camera->world.translate.x) * (ni->world.translate.x - camera->world.translate.x) +
										(ni->world.translate.y - camera->world.translate.y) * (ni->world.translate.y - camera->world.translate.y) +
										(ni->world.translate.z - camera->world.translate.z) * (ni->world.translate.z - camera->world.translate.z)) :
			                        -1.0f;
			logger::debug(
				"[SCM] high-priority light demand-skipped: light={:#x} name={} percentile={:.2f} score={:.1f} demandMax={} streak={} centerDist={:.1f}",
				reinterpret_cast<uintptr_t>(skip.light), ni ? ni->name.c_str() : "?", percentile,
				skip.entry->lastScore, demandMax, skip.entry->untouchedSamples, dist);
		}

		// Refresh desiredScale for skip-eligible entries too: they never reach
		// `pending`, so without this a stale-high class outranks genuinely visible
		// lights in the atlas rank budget for the whole skip window.
		auto refreshSkippedDesiredScale = [&](LightEntry* e) {
			if (auto* ni = e->Light->light.get()) {
				const auto geom = ComputeLightGeometry(e->Light, camera, ni->GetLightRuntimeData().radius.x);
				float sizeProxy = geom.sizeProxy;
				if (geom.attCam <= 0.0f && geom.attPlr <= 0.0f)
					sizeProxy = std::min(sizeProxy, 0.25f);
				e->desiredScale = AtlasActive() ?
				                      TileScaleForCoverage(sizeProxy, baseTileTexels, e->desiredScale) :
				                      1.0f;
				if (AtlasActive() && LitCapsTile(*e))
					e->desiredScale = std::min(e->desiredScale, kTileScaleQuarter);
				if (!AtlasActive())
					e->pendingScale = e->desiredScale;
			}
		};
		for (const auto& skip : highPrioritySkips)
			refreshSkippedDesiredScale(skip.entry);
		for (auto* e : sleepSkips)
			refreshSkippedDesiredScale(e);
		for (auto* e : cameraHoldSkips)
			refreshSkippedDesiredScale(e);
		for (auto* e : newLightSkips)
			refreshSkippedDesiredScale(e);
	}

	/// Computes RedrawScore (the admission deadline) and desiredScale for
	/// every pending candidate.
	static void ScorePendingLights(RE::NiCamera* camera, int32_t now, float baseTileTexels, bool auditDemand,
		const std::vector<double>& scoreRank, const std::vector<LightEntry*>& pending)
	{
		for (auto* e : pending) {
			// Measured unconditionally: both the formula and schedDirty's displacementTexels
			// check need it against the same e->lastRenderedPos; deadzoning below only
			// masks flicker jitter, never genuine cumulative drift.
			double displacementMagnitude = 0.0;
			double formulaDisplacement = 0.0;
			if (auto* nilight = e->Light->light.get()) {
				const auto curr = ShadowOrigin(nilight);
				float dx = curr.x - e->lastRenderedPos.x;
				float dy = curr.y - e->lastRenderedPos.y;
				float dz = curr.z - e->lastRenderedPos.z;
				displacementMagnitude = static_cast<double>(sqrtf(dx * dx + dy * dy + dz * dz));
				formulaDisplacement = displacementMagnitude;

				// Deadzone sub-texel motion: idle-jitter wobble under a texel previously
				// read as "displacement" every frame, showing as flicker on torches/braziers.
				const float radius = nilight->GetLightRuntimeData().radius.x;
				if (radius > 0.0f) {
					const float approxPosStep = radius /
					                            std::max(baseTileTexels * std::max(e->pendingScale, kTileScaleFloor), 1.0f);
					// approxPosStep shrinks as tile resolution grows, but flicker jitter is
					// a fixed world-space wobble that can exceed one texel at full class --
					// floor at the light's own flicker amplitude unless its shadow origin already holds still.
					const float deadzone = std::max(approxPosStep, curr == nilight->world.translate ? FlickerMovementAmplitude(nilight) : 0.0f);
					if (formulaDisplacement < static_cast<double>(std::max(deadzone, 1e-4f)))
						formulaDisplacement = 0.0;
				}
			}

			// Computed OUTSIDE the accumulate so admission can't deadlock on a
			// latch that only updates after admission.
			uint32_t dynamicCasters = e->cachedSkinnedCasters;
			if (PlayerWithinLightRadius(e->Light))
				dynamicCasters++;
			if (dynamicCasters == 0) {
				if (const auto splitIt = s_splitState.find(e->Light);
					splitIt != s_splitState.end() && splitIt->second.sawDynamicLastAccum)
					dynamicCasters = 1;
			}

			double interval = 0.0;
			if (s_formulaRedrawInterval) {
				ZoneScopedN("SCM::Score::Formula");
				SetupLightFormula(e->Light, camera, 0);
				// e->Index is the pool index. Beyond PointLightEnd are converted slots.
				if (e->Index >= s_lights.PointLightEnd(s_settings.ShadowLightCount))
					FormulaHelper::SetParam(kFormulaParam_LightConverted, 1.0);

				// Exposed as `lightdisplacement` so the formula can prioritise fast-moving
				// lights without relying on distance-to-camera alone.
				FormulaHelper::SetParam(kFormulaParam_LightDisplacement, formulaDisplacement);
				FormulaHelper::SetParam(kFormulaParam_LightDynamicCasters, static_cast<double>(dynamicCasters));

				// NaN/inf reaches std::sort via RedrawScore otherwise -- UB (see
				// the budget formula above for the same sanitize pattern).
				const double v = s_formulaRedrawInterval->Calculate();
				interval = std::isfinite(v) ? v : 0.0;
			}
			interval += 1.0;
			// The formula's displacement tail can pull interval negative; the
			// importance multiply below only sorts correctly for interval >= 0,
			// else a negative value scaled down inverts priority.
			interval = std::max(interval, 0.0);

			// Contribution-weighted: interval *= kMaxMult *
			// (kMinMult/kMaxMult)^scorePercentile. Top-percentile lights
			// get x(kMinMult/kMaxMult), bottom-percentile get x1.

			float importance = 0.0f;
			float sizeProxy = 0.0f;

			if (auto* ni = e->Light->light.get()) {
				ZoneScopedN("SCM::Score::LightGeometry");
				const auto geom = ComputeLightGeometry(e->Light, camera, ni->GetLightRuntimeData().radius.x);
				// Legacy contribution metric, kept for the UI table and
				// s_highImportanceLightCount; ranking decisions use lastScore
				// (the ScoreFormula value) so one function owns priority.
				importance = geom.lum * std::max(geom.coverage, std::max(geom.attCam, geom.attPlr) * 0.3f);
				sizeProxy = geom.sizeProxy;
				// Unreachable from camera or player: cap its tile class so
				// out-of-range lights stop hoarding tiles the rank budget
				// then can't give to visible lights.
				if (geom.attCam <= 0.0f && geom.attPlr <= 0.0f)
					sizeProxy = std::min(sizeProxy, 0.25f);

				// Q2 headroom bands. Sub-tap must not be lumped into
				// "occluded": a light illuminating only thin geometry can
				// read zero for many samples (one tap per 64x64 tile)
				// while being plainly visible.
				const int32_t demandSlot = auditDemand && DemandSampleUsable() ? DemandSlotFor(*e) : -1;
				if (demandSlot >= 0) {
					s_schedDiag.demand_slotted++;
					if (s_shadowDemand.maxLatest[demandSlot] == 0) {
						s_schedDiag.demand_zero++;
						if (s_shadowDemand.tileCount > 0 &&
							geom.screenArea * static_cast<float>(s_shadowDemand.tileCount) < 1.0f)
							s_schedDiag.demand_sub_tap++;
					}
				}
			}

			// Exponential interval scaling driven by the light's priority
			// PERCENTILE among currently slotted lights (scale-invariant
			// to user formula rescaling): maxScale*(minScale/maxScale)^pct.
			float kMaxMult = s_settings.ImportanceMaxScale;
			float kMinMult = std::min(s_settings.ImportanceMinScale, kMaxMult);
			float clampedImp = ScorePercentile(scoreRank, e->lastScore);
			interval *= static_cast<double>(kMaxMult * powf(kMinMult / kMaxMult, clampedImp));

			e->RedrawScore = e->LastDrawnFrame + interval;
			e->lastImportance = importance;

			e->desiredScale = AtlasActive() ?
			                      TileScaleForCoverage(sizeProxy, baseTileTexels, e->desiredScale) :
			                      1.0f;
			if (AtlasActive() && LitCapsTile(*e))
				e->desiredScale = std::min(e->desiredScale, kTileScaleQuarter);
			// Atlas mode: the render-pass rank budget owns pendingScale.
			if (!AtlasActive())
				e->pendingScale = e->desiredScale;

			// Position step scaled to the tile class: at 128px a fire's flicker orbit
			// is sub-texel and must not bust the cache; at full class it should.
			float posStep = 1.0f;
			if (auto* ni2 = e->Light->light.get()) {
				const float texels = baseTileTexels * std::max(e->pendingScale, kTileScaleFloor);
				posStep = ni2->GetLightRuntimeData().radius.x / std::max(texels, 1.0f);
			}
			// ComputeShadowGeomHash's full geomList walk measured ~17us/light; reuse
			// the cached hash until the caster count changes or this many frames pass.
			constexpr int32_t kGeomHashRehashInterval = 4;
			const auto geomSize = static_cast<std::uint32_t>(e->Light->geomList.size());
			const bool dueForRehash = e->lastHashComputeFrame < 0 ||
			                          geomSize != e->lastHashGeomListSize ||
			                          (now - e->lastHashComputeFrame) >= kGeomHashRehashInterval;
			if (dueForRehash) {
				ZoneScopedN("SCM::Score::GeomHash");
				e->cachedPendingGeomHash = ComputeShadowGeomHash(e->Light, posStep, e->cachedSkinnedCasters);
				e->lastHashComputeFrame = now;
				e->lastHashGeomListSize = geomSize;
			}
			// Player proxy folded in every frame, uncached -- see
			// FoldPlayerCasterProxy's comment for why it can't ride the
			// walk-cost cache above.
			e->pendingGeomHash = FoldCarrierAim(FoldPlayerCasterProxy(e->cachedPendingGeomHash, e->Light, posStep), e->Light, posStep);

			// 0 (visible/unmeasured) unless a real GPU reading confirms absence. MAX
			// channel + streak, not an EMA -- an EMA's magnitude scales with tile
			// count, so no fixed threshold would be resolution-stable.
			float occlusionConfidence = 0.0f;
			if (DemandSampleUsable() && e->LastDrawnFrame >= 0) {
				const int32_t demandSlot = DemandSlotFor(*e);
				if (demandSlot >= 0) {
					// Debug-only cross-check that the demand slot and atlas slot agree.
					assert(e->Index == demandSlot && e->Index == GetShadowSlot(e->Light));
					if (s_shadowDemand.maxLatest[demandSlot] <= kDemandUntouchedMaxRaw) {
						const float fullStreak = static_cast<float>(
							std::max(1u, EffectiveZeroDemandStreak() / kOccludedStretchStreakDivisor));
						occlusionConfidence = std::clamp(
							static_cast<float>(e->untouchedSamples) / fullStreak, 0.0f, 1.0f);
					}
				}
			}
			// Floored at 1: fed into std::clamp below as `hi` against `lo`=1.0, so a
			// sub-1 setting (devbench JSON bypasses the UI's 4-60 range) would invert lo/hi (UB).
			const double redrawIntervalMaxFrames = std::max(1.0, static_cast<double>(s_settings.RedrawIntervalMaxFrames));
			const double occludedCeilingFrames = redrawIntervalMaxFrames * kOccludedRedrawMultiplier;

			// Eligibility is a FILTER ahead of RedrawScore ranking, so "not due yet"
			// and "provably unchanged" can't be conflated; staggered age fallback backstops hash false negatives.
			const double backstopBaseFrames = static_cast<double>(kSleepRedrawIntervalFrames) +
			                                  static_cast<double>(occlusionConfidence) *
			                                      (occludedCeilingFrames - static_cast<double>(kSleepRedrawIntervalFrames));
			// Modulo by the window itself, not a fixed `index % 7`, which left same-phase
			// lights re-triggering as one batch. Capped to 60% so no index shrinks it to ~1 frame.
			const int32_t backstopWindowFrames = std::max(static_cast<int32_t>(backstopBaseFrames), 1);
			const int32_t backstopSpreadCap = std::max(1, static_cast<int32_t>(backstopWindowFrames * 0.6));
			const int32_t staggeredBackstopWindow =
				backstopWindowFrames - ((e->Index * kSleepStaggerStride) % backstopSpreadCap);
			const double displacementTexels =
				formulaDisplacement / static_cast<double>(std::max(posStep, 1e-4f));
			// A slot with no tile at all must count as invalid too, not just a
			// present-but-invalid one, or a fully freed slot can sample
			// unshadowed indefinitely. Gated on AtlasActive() so non-atlas mode
			// doesn't force every light dirty every frame.
			AtlasTileTexels schedDirtyTile{};
			const bool tileInvalid = AtlasActive() &&
			                         (!GetSlotTileTexels(e->Index, schedDirtyTile) || !schedDirtyTile.contentValid);
			const bool staticCompositePending = SlotStaticCompositePending(e->Index);
			const bool scaleDirty = ScaleChangeNeedsRedraw(*e, e->Index);
			const bool otherDirty = e->LastDrawnFrame < 0 ||
			                        e->lastGeomHash == 0 ||
			                        e->pendingGeomHash != e->lastGeomHash ||
			                        displacementTexels >= 1.0 ||
			                        tileInvalid ||
			                        staticCompositePending ||
			                        (now - e->LastDrawnFrame) >= staggeredBackstopWindow;
			if (e->pendingScale == e->renderedScale) {
				e->countedScaleEvent = 0.0f;
				e->countedPromotionRedundantEvent = 0.0f;
			} else if (!otherDirty) {
				if (scaleDirty) {
					if (e->pendingScale != e->countedScaleEvent) {
						s_scalePromotionRedraws.fetch_add(1, std::memory_order_relaxed);
						e->countedScaleEvent = e->pendingScale;
					}
				} else if (e->pendingScale > e->renderedScale) {
					if (e->pendingScale != e->countedPromotionRedundantEvent) {
						s_scalePromotionRedundantAvoided.fetch_add(1, std::memory_order_relaxed);
						e->countedPromotionRedundantEvent = e->pendingScale;
					}
				} else if (e->pendingScale != e->countedScaleEvent) {
					s_scaleDemotionRedrawsAvoided.fetch_add(1, std::memory_order_relaxed);
					e->countedScaleEvent = e->pendingScale;
				}
			}
			e->schedDirty = otherDirty || scaleDirty;

			// VSM-style demand tiebreaker: must stay in RedrawScore's native frame-count
			// scale, or a too-large term becomes the sort key instead of a tiebreaker.
			if (occlusionConfidence > 0.0f) {
				const double demandHeadroomFrames = occludedCeilingFrames - redrawIntervalMaxFrames;
				e->RedrawScore += static_cast<double>(occlusionConfidence) * demandHeadroomFrames;
			}

			// Bound total delay so a light returning from a long skip can't monopolize
			// admission via an ancient deadline. Floor of 1 closes a tie-window where displacement is exactly 0.
			const double effectiveMaxFrames = redrawIntervalMaxFrames +
			                                  static_cast<double>(occlusionConfidence) *
			                                      (occludedCeilingFrames - redrawIntervalMaxFrames);
			const double effectiveDelay = std::clamp(e->RedrawScore - e->LastDrawnFrame, 1.0, effectiveMaxFrames);
			e->RedrawScore = e->LastDrawnFrame + effectiveDelay;
			// Backlog clamp: bound by occludedCeilingFrames (worst delay ANY light can
			// accumulate), not this light's effectiveMaxFrames -- else confidence
			// collapsing would clip legitimately-earned age.
			const double maxBacklogFrames = occludedCeilingFrames + static_cast<double>(s_settings.ShadowLightCount);
			e->RedrawScore = std::max(e->RedrawScore, static_cast<double>(now) - maxBacklogFrames);

			// Desync a tied batch: similarly-idle lights can share byte-identical
			// RedrawScore and re-sync every cycle (reads as flicker). Bounded to THIS
			// light's own delay, never the shared ceiling, so it can't invert priority.
			const int32_t staggerCapFrames = std::max(1, static_cast<int32_t>(effectiveDelay * 0.5));
			const int32_t deadlineStagger = (e->Index * 41) % staggerCapFrames;
			e->RedrawScore -= static_cast<double>(deadlineStagger);

			// Unshadowed is strictly worse than stale, so a blank tile is due
			// now -- unless a real admission already left it invalid, in
			// which case back off geometrically instead of wasting a slot on
			// content that can't currently render (capped to effectiveMaxFrames).
			if (tileInvalid) {
				if (e->awaitingTileResult) {
					e->tileFailStreak = std::min(e->tileFailStreak + 1, kTileBackoffMaxStreak);
					e->tileRetryFrame = now + (kTileBackoffStepFrames << (e->tileFailStreak - 1));
					e->awaitingTileResult = false;
				}
				if (e->tileFailStreak > 0 && now < e->tileRetryFrame) {
					e->RedrawScore = std::max(e->RedrawScore, static_cast<double>(e->tileRetryFrame));
					e->RedrawScore = std::min(e->RedrawScore, e->LastDrawnFrame + effectiveMaxFrames);
				} else {
					e->RedrawScore = std::min(e->RedrawScore, static_cast<double>(now));
				}
			} else {
				e->awaitingTileResult = false;
				e->tileFailStreak = 0;
				e->tileRetryFrame = -1;
			}

			if (staticCompositePending)
				e->RedrawScore = std::min(e->RedrawScore, static_cast<double>(now));

			// Skinned pose animation never registers in the geom hash, so a
			// light with live dynamic casters is dirty the moment it is due.
			// Keyed on the fully-adjusted RedrawScore (importance, occlusion
			// stretch, stagger) so this cannot disagree with the admission gate.
			if (dynamicCasters > 0 && e->RedrawScore <= static_cast<double>(now))
				e->schedDirty = true;

			// Demanded redraws/frame vs actual admissions/frame distinguishes a tuning
			// problem (demand within capacity) from genuine overload.
			s_schedDiag.demand_ratio += 1.0 / effectiveDelay;
		}
	}

	/// Records a redraw admission, starting the fade-in ramp only for a light that
	/// has never rendered shadow content. LightEntry::Clear() and atlas tile
	/// eviction both reset LastDrawnFrame on lights that were already correctly
	/// shadowed; re-fading those blends a valid shadow back toward fully lit.
	static void AdmitRedraw(LightEntry* e, int32_t now)
	{
		if (e->LastDrawnFrame < 0) {
			const auto* ni = e->Light ? e->Light->light.get() : nullptr;
			PruneIfOversized(s_everHadShadow, 1024);
			const bool firstShadow = !ni || s_everHadShadow.insert(ni).second;
			if ((firstShadow || e->fadeOnAdmit) && !(AtlasActive() && HasSampledShadowForOwner(ni)))
				e->FadeStartSeconds = Util::GetNowSecs();
		}
		e->fadeOnAdmit = false;
		e->LastDrawnFrame = now;
		// Consumed by the next scoring pass to tell a genuine tile-invalid
		// failure apart from a light that simply hasn't been tried yet.
		e->awaitingTileResult = true;
	}

	/// Redraws each seated light in a_lights still showing a moving body's last pose, past the budget once it is spent: one left
	/// for a later frame darkens the body for a frame.
	static void FollowPoses(const std::vector<LightEntry*>& a_lights, int32_t now, int& maxRedraw, int32_t& budgetRemain,
		bool a_latchGeomHash)
	{
		for (auto* e : a_lights) {
			// The tile being sampled, not a staged promotion's: the sampled one still shows the old pose.
			AtlasRectUV sampled{};
			if (e->RedrawFrame || !NeedsPose(*e) || !GetSlotAtlasRectUV(e->Index, sampled) ||
				DeferNewShadowLight(e->LastDrawnFrame, s_settings.AllowDrawNewLight, e->playerProtected))
				continue;
			const int32_t cost = s_budget.GetCost(e->Light);
			if (maxRedraw <= 0 || cost > budgetRemain) {
				s_schedDiag.player_forced_past_budget++;
				s_playerForcedPastBudgetTotal.fetch_add(1, std::memory_order_relaxed);
			}
			budgetRemain -= cost;
			--maxRedraw;
			e->RedrawFrame = true;
			AdmitRedraw(e, now);
			if (a_latchGeomHash)
				e->lastGeomHash = e->pendingGeomHash;
		}
	}

	/// Sorts `pending` by admission priority and admits candidates until
	/// maxRedraw/budgetRemain runs out. Also outputs entry state so the Q2
	/// counterfactual replay can retrace the identical algorithm and ordering.
	static void SortAndAdmitPendingLights(std::vector<LightEntry*>& pending, int32_t now, int& maxRedraw,
		int32_t& budgetRemain, bool& isFirst, int& cfMaxRedrawStart, int32_t& cfBudgetStart, bool& cfIsFirstStart,
		bool& anyCostRejected, uint32_t& starvationFloorFrames)
	{
		// Count lights meaningfully illuminating the viewer area.
		s_highImportanceLightCount = static_cast<uint32_t>(
			std::count_if(pending.begin(), pending.end(),
				[](const LightEntry* e) { return e->lastImportance > 0.1f; }));

		// Dirty before clean, RedrawScore ascending. Starvation escape: a light
		// pinned at confidence=1 never redraws to correct it, so a stall past
		// starvationFloorFrames forces it through the isFirst floor.
		starvationFloorFrames = static_cast<uint32_t>(
			std::max(1.0, static_cast<double>(s_settings.RedrawIntervalMaxFrames)) * kOccludedRedrawMultiplier);
		std::sort(pending.begin(), pending.end(), [starvationFloorFrames](const LightEntry* a, const LightEntry* b) {
			return ScheduleOrderLess(starvationFloorFrames, a, b);
		});

		// Winners latch the scoring-pass hash: staleness is bounded by
		// kGeomHashRehashInterval, inside the kSleepRedrawIntervalFrames backstop.
		auto latchGeomHash = [](LightEntry* e) {
			e->lastGeomHash = e->pendingGeomHash;
		};

		// Entry state so the Q2 counterfactual can replay identically on untouched copies.
		cfMaxRedrawStart = maxRedraw;
		cfBudgetStart = budgetRemain;
		cfIsFirstStart = isFirst;
		// A candidate refused purely for cost is still saturation: the loop doesn't
		// break on it (a cheaper entry may fit), so maxRedraw/budgetRemain alone can misread "not saturated".
		anyCostRejected = false;

		for (auto* e : pending) {
			if (!e->playerProtected && (maxRedraw <= 0 || budgetRemain <= 0))
				break;
			DueGate gate = DueGateFor(e, now, isFirst);
			if (e->playerProtected && gate == DueGate::Stop)
				gate = DueGate::Skip;
			if (gate == DueGate::Stop)
				break;
			if (gate == DueGate::Skip)
				continue;
			int32_t budgetEstimate = s_budget.GetCost(e->Light);
			if (e->playerProtected && (maxRedraw <= 0 || budgetEstimate > budgetRemain)) {
				AtlasTileTexels held{};
				if (!isFirst && AtlasActive() && GetSlotTileTexels(e->Index, held) && held.contentValid) {
					anyCostRejected |= budgetEstimate > budgetRemain;
					continue;
				}
				s_schedDiag.player_forced_past_budget++;
				s_playerForcedPastBudgetTotal.fetch_add(1, std::memory_order_relaxed);
			}
			if (isFirst) {
				if (!s_lights.Sun || e->Index > 0)
					budgetRemain -= budgetEstimate;
				maxRedraw--;
				e->RedrawFrame = true;
				AdmitRedraw(e, now);
				latchGeomHash(e);
				isFirst = false;
				continue;
			}
			if (e->playerProtected || budgetEstimate <= budgetRemain) {
				budgetRemain -= budgetEstimate;
				maxRedraw--;
				e->RedrawFrame = true;
				AdmitRedraw(e, now);
				latchGeomHash(e);
				continue;
			}
			anyCostRejected = true;
		}
	}

	/// Replays the identical admission algorithm on a counterfactual pool (scratch
	/// state only) to measure how many redraws the demand skip buys or costs.
	static void AuditDemandCounterfactual(bool auditDemand, const std::vector<LightEntry*>& pending,
		const std::vector<HighPrioritySkip>& highPrioritySkips, int cfMaxRedrawStart, int32_t cfBudgetStart,
		bool cfIsFirstStart, uint32_t starvationFloorFrames, int maxRedraw, int32_t budgetRemain,
		bool anyCostRejected, int32_t now)
	{
		// Q2: replay the identical admission algorithm on a counterfactual pool and
		// diff against what really admitted. Pool flips with the setting: skip OFF
		// replay REMOVES candidates from `pending`; skip ON replay ADDS them back.
		if (auditDemand) {
			int realAdmitted = 0;
			for (auto* e : pending)
				if (e->RedrawFrame)
					realAdmitted++;

			if (!s_settings.SkipZeroDemandRedraw) {
				int cfMaxRedraw = cfMaxRedrawStart;
				int32_t cfBudget = cfBudgetStart;
				bool cfIsFirst = cfIsFirstStart;
				int cfAdmitted = 0;

				auto admit = [&](LightEntry* e) {
					cfAdmitted++;
					if (e->RedrawFrame)
						return;
					// Admitted only in the counterfactual: the lights the skip would buy.
					// Their demand decides real quality win vs another invisible light taking the slot.
					s_schedDiag.demand_swap_in++;
					const int32_t slot = DemandSlotFor(*e);
					if (slot < 0 || s_shadowDemand.maxLatest[slot] > kDemandUntouchedMaxRaw)
						s_schedDiag.demand_swap_in_above_eps++;
				};

				for (auto* e : pending) {
					if (!NeedsPose(*e) && DemandSkipCandidate(*e))
						continue;
					if (cfMaxRedraw <= 0 || cfBudget <= 0)
						break;
					const DueGate gate = DueGateFor(e, now, cfIsFirst);
					if (gate == DueGate::Stop)
						break;
					if (gate == DueGate::Skip)
						continue;
					const int32_t cost = s_budget.GetCost(e->Light);
					if (cfIsFirst) {
						if (!s_lights.Sun || e->Index > 0)
							cfBudget -= cost;
						cfMaxRedraw--;
						cfIsFirst = false;
						admit(e);
						continue;
					}
					if (cost <= cfBudget) {
						cfBudget -= cost;
						cfMaxRedraw--;
						admit(e);
					}
				}
				// Positive only when the candidate set drops below budget; saturated
				// regime just reallocates budget, staying zero by design.
				s_schedDiag.demand_redraws_saved = realAdmitted - cfAdmitted;
				s_demandSwapInTotal.fetch_add(
					static_cast<uint64_t>(s_schedDiag.demand_swap_in), std::memory_order_relaxed);
			} else {
				int cfMaxRedraw = cfMaxRedrawStart;
				int32_t cfBudget = cfBudgetStart;
				bool cfIsFirst = cfIsFirstStart;
				int cfAdmittedUnion = 0;

				// pending already excludes the real skips; merge them back in by
				// RedrawScore so the replay sees the rank order without the skip.
				static std::vector<LightEntry*> s_cfUnion;
				s_cfUnion.clear();
				s_cfUnion.reserve(pending.size() + highPrioritySkips.size());
				s_cfUnion.insert(s_cfUnion.end(), pending.begin(), pending.end());
				for (const auto& skip : highPrioritySkips)
					s_cfUnion.push_back(skip.entry);
				// Same ordering the real sort above uses -- a mismatched comparator
				// here would desync this counterfactual from the live scheduler.
				std::sort(s_cfUnion.begin(), s_cfUnion.end(), [starvationFloorFrames](const LightEntry* a, const LightEntry* b) {
					return ScheduleOrderLess(starvationFloorFrames, a, b);
				});

				for (auto* e : s_cfUnion) {
					if (cfMaxRedraw <= 0 || cfBudget <= 0)
						break;
					const DueGate gate = DueGateFor(e, now, cfIsFirst);
					if (gate == DueGate::Stop)
						break;
					if (gate == DueGate::Skip)
						continue;
					const int32_t cost = s_budget.GetCost(e->Light);
					if (cfIsFirst) {
						if (!s_lights.Sun || e->Index > 0)
							cfBudget -= cost;
						cfMaxRedraw--;
						cfIsFirst = false;
						cfAdmittedUnion++;
						continue;
					}
					if (cost <= cfBudget) {
						cfBudget -= cost;
						cfMaxRedraw--;
						cfAdmittedUnion++;
					}
				}
				// Positive = redraws the live skip actually prevented this frame (union
				// replay admits more than really ran); zero in the saturated regime.
				s_schedDiag.demand_redraws_saved = cfAdmittedUnion - realAdmitted;
			}
			if (s_schedDiag.demand_redraws_saved > 0)
				s_demandRedrawsSavedTotal.fetch_add(
					static_cast<uint64_t>(s_schedDiag.demand_redraws_saved), std::memory_order_relaxed);
		}
		// anyCostRejected counts as saturated even when maxRedraw/
		// budgetRemain didn't bottom out -- see the loop above.
		if (auditDemand) {
			s_schedDiag.demand_budget_saturated = maxRedraw <= 0 || budgetRemain <= 0 || anyCostRejected;
			s_demandSkipEligibleTotal.fetch_add(
				static_cast<uint64_t>(s_schedDiag.demand_skip_eligible), std::memory_order_relaxed);
		}
	}

	static void RunShadowRedrawScheduleLoop(RE::NiCamera* camera, double budget)
	{
		ZoneScopedN("SCM::ScheduleLoop");
		int maxRedraw = std::min(s_settings.MaxRedrawPerFrame, s_lights.Size);
		int32_t budgetRemain = static_cast<int32_t>(budget * 1000.0);
		bool isFirst = true;
		int32_t now = *globals::game::frameCounter;

		const bool followsPose = AtlasActive() && s_settings.ProtectPlayerShadows && globals::game::player;
		if (!followsPose)
			ForgetPlayerPose();
		const bool playerMoving = followsPose && PoseChanging(*globals::game::player, s_playerPose);
		if (playerMoving || s_playerWasMoving)
			s_lastPlayerMotionFrame = now;
		s_playerWasMoving = playerMoving;
		if (AtlasActive() && s_settings.ProtectPlayerShadows)
			TrackActorPoses(now);
		else
			s_actorPoses.clear();

		// Maintains the per-slot consecutive-absence streak, consumed by the audit's
		// Q2 counterfactual, the real hard skip, and occlusionConfidence further down.
		const bool auditDemand = s_shadowDemand.instrumentation;
		AdvanceDemandStreaks();

		// Eligible population, counted over the whole pool so the ceiling metric means
		// the same thing whether or not the skip is live.
		if (auditDemand)
			for (int i = 0; i < s_lights.Size; i++)
				if (s_lights.Lights[i].Light && DemandSkipCandidate(s_lights.Lights[i]))
					s_schedDiag.demand_skip_eligible++;

		// Clear RedrawFrame on slots OUTSIDE the point-light range (converted).
		// PointLightEnd accounts for the sun bookkeeping slot when Sun=true.
		for (int i = s_lights.PointLightEnd(s_settings.ShadowLightCount); i < s_lights.Size; i++)
			s_lights.Lights[i].RedrawFrame = false;

		// First pass: sun only. Point-light slots fall through to the importance-scored
		// pending loop so new lights compete fairly with existing redraws.
		for (int i = 0; i < s_lights.Size; i++) {
			auto& e = s_lights.Lights[i];
			if (!e.Light) {
				e.RedrawFrame = false;
				continue;
			}
			e.RedrawFrame = (i == 0 && s_lights.Sun);
			if (e.RedrawFrame) {
				e.LastDrawnFrame = now;
				maxRedraw--;
				// Sun's budget cost is bookkept at 0, so no budgetRemain decrement.
				// isFirst deliberately survives the sun -- it's the point lights'
				// starvation guarantee, which the sun used to consume.
			}
		}

		if (maxRedraw > 0 && budgetRemain > 0) {
			std::vector<LightEntry*> pending;
			// A demand-skipped light whose lastScore ranks above the live pool's
			// median contradicts the demand system's verdict; logged once per episode.
			static std::vector<HighPrioritySkip> highPrioritySkips;
			highPrioritySkips.clear();
			// Sleep-skipped entries never reach `pending` either, so without their own
			// desiredScale refresh a skipped light can go small/distant/occluded and
			// keep outranking visible lights on stale geometry.
			static std::vector<LightEntry*> sleepSkips;
			sleepSkips.clear();
			// Same reasoning applies to held and not-yet-admitted lights.
			static std::vector<LightEntry*> cameraHoldSkips;
			cameraHoldSkips.clear();
			static std::vector<LightEntry*> newLightSkips;
			newLightSkips.clear();
			{
				ZoneScopedN("SCM::ScheduleLoop::Classify");
				ClassifyPendingLights(now, pending, highPrioritySkips, sleepSkips, cameraHoldSkips, newLightSkips);
			}

			// Base texels for the coverage classifier; lazily captured from the live
			// texture, so fall back until it is readable.
			const float baseTileTexels = s_initialShadowMapResolution > 0 ?
			                                 static_cast<float>(s_initialShadowMapResolution) :
			                                 2048.0f;

			// Priority percentile across the live pool: 1.0 = highest score.
			// Rank, not raw value, so the redraw curve is invariant to the
			// user formula's scale.
			static std::vector<double> scoreRank;
			scoreRank.clear();
			for (int i = 0; i < s_lights.Size; i++)
				if (s_lights.Lights[i].Light)
					scoreRank.push_back(s_lights.Lights[i].lastScore);
			std::sort(scoreRank.begin(), scoreRank.end());

			{
				ZoneScopedN("SCM::ScheduleLoop::RefreshSkipped");
				LogAndRefreshSkippedLights(camera, baseTileTexels, scoreRank, highPrioritySkips, sleepSkips,
					cameraHoldSkips, newLightSkips);
			}

			{
				ZoneScopedN("SCM::ScheduleLoop::Score");
				ScorePendingLights(camera, now, baseTileTexels, auditDemand, scoreRank, pending);
			}

			int cfMaxRedrawStart = 0;
			int32_t cfBudgetStart = 0;
			bool cfIsFirstStart = false;
			bool anyCostRejected = false;
			uint32_t starvationFloorFrames = 0;
			{
				ZoneScopedN("SCM::ScheduleLoop::SortAdmit");
				SortAndAdmitPendingLights(pending, now, maxRedraw, budgetRemain, isFirst, cfMaxRedrawStart,
					cfBudgetStart, cfIsFirstStart, anyCostRejected, starvationFloorFrames);
			}

			// Before the pose follow, which its replay does not make.
			AuditDemandCounterfactual(auditDemand, pending, highPrioritySkips, cfMaxRedrawStart, cfBudgetStart,
				cfIsFirstStart, starvationFloorFrames, maxRedraw, budgetRemain, anyCostRejected, now);
			if (AtlasActive())
				FollowPoses(pending, now, maxRedraw, budgetRemain, true);
		} else if (AtlasActive()) {
			// With no budget the pass is skipped, but a seated light still showing a moving body's last pose is redrawn.
			static std::vector<LightEntry*> seated;
			GatherSeatedLights(seated, true);
			FollowPoses(seated, now, maxRedraw, budgetRemain, false);
		}
	}

	static void TrackRedrawStallStats()
	{
		ZoneScopedN("SCM::Scheduler::StallStats");
		// Deliberately outside the maxRedraw>0/budgetRemain>0 guard above: a
		// frame where the scheduler bails entirely is the worst case for a
		// stall, and it must still be counted.
		const int32_t now = *globals::game::frameCounter;
		s_redrawnLightsThisFrame = 0;
		s_schedDiag.stall_max = 0;
		s_schedDiag.stall_over_threshold = 0;
		s_schedDiag.stall_worst_slot = -1;
		for (int j = s_lights.PointLightFirst(); j < s_lights.PointLightEnd(s_settings.ShadowLightCount); j++) {
			auto& e = s_lights.Lights[j];
			if (e.RedrawFrame)
				++s_redrawnLightsThisFrame;
			// Reset on admission or going clean; frozen while skippedThisFrame or
			// backing off from a tile-invalid failure (not a scheduler stall).
			const bool tileBackoffActive = e.tileFailStreak > 0 && now < e.tileRetryFrame;
			if (!e.Light || e.RedrawFrame || !e.schedDirty)
				e.dirtyStallFrames = 0;
			else if (!e.skippedThisFrame && !tileBackoffActive && e.dirtyStallFrames < 0xFFFFu)
				++e.dirtyStallFrames;
			if (static_cast<int>(e.dirtyStallFrames) > s_schedDiag.stall_max) {
				s_schedDiag.stall_max = e.dirtyStallFrames;
				s_schedDiag.stall_worst_slot = j;
			}
			if (e.dirtyStallFrames >= kStallReportThreshold)
				s_schedDiag.stall_over_threshold++;
		}

		// EWMA so the UI counter doesn't flicker frame-to-frame.
		s_redrawnLightsSmoothed = 0.8f * s_redrawnLightsSmoothed + 0.2f * s_redrawnLightsThisFrame;
	}

	// Paired with IsLightAliveNow as the two-stage validity check before any
	// virtual dispatch: still alive, and vtable non-zero (freed-and-zeroed via
	// a path that bypassed ref-counting).
	static bool IsVtableValid(RE::BSShadowLight* l)
	{
		return l && *reinterpret_cast<const uintptr_t*>(l) != 0;
	}

	// Still in activeShadowLights? ClearLightArrays (+ ResetSession/skip) keeps us
	// from scanning a torn-down array; SafeUsable (SEH) is the remaining backstop.
	static bool IsLightAliveNow(RE::ShadowSceneNode::RUNTIME_DATA* shadowSceneNodeRT, RE::BSShadowLight* sunLight, RE::BSShadowLight* l)
	{
		if (!l)
			return false;
		if (l == sunLight)
			return true;
		for (auto& sp : shadowSceneNodeRT->activeShadowLights)
			if (sp.get() == l)
				return true;
		return false;
	}

	static bool RunAtomicMutationLoop(RE::ShadowSceneNode* ssn, RE::NiCamera* camera,
		RE::BSShadowLight* sunLight, std::vector<CandidateLight>& candidates, int& doneLightCount)
	{
		auto* shadowSceneNodeRT = &ssn->GetRuntimeData();

		// See IsLightAliveNow/IsVtableValid for the two-stage validity contract.
		auto isAliveNow = [shadowSceneNodeRT, sunLight](RE::BSShadowLight* l) -> bool {
			return IsLightAliveNow(shadowSceneNodeRT, sunLight, l);
		};
		auto isVtableValid = [](RE::BSShadowLight* l) -> bool {
			return IsVtableValid(l);
		};
		auto isUsableLight = [&](RE::BSShadowLight* l) -> bool {
			return isAliveNow(l) && isVtableValid(l);
		};

		auto findSlotForLight = [](RE::BSShadowLight* l) -> int {
			for (int i = 0; i < s_lights.Size; i++)
				if (s_lights.Lights[i].Light == l)
					return i;
			return -1;
		};

		// Convert (keeps diffuse via cluster) or Disable (vanishes)? Spots always
		// Disable -- ConvertLight would make the cone spherical and bleed through walls.
		auto convertOrDisable = [&](RE::BSShadowLight* light, bool allowConvert) -> bool {
			const bool isSpot = light->GetIsFrustumLight();
			const bool forceConvert = s_pinConvert.count(reinterpret_cast<uintptr_t>(light)) > 0;
			if (allowConvert && (s_settings.ConvertExcessToNormal || forceConvert) && !isSpot) {
				ConvertLight(light, ssn, false);
				return true;
			}
			DisableLight(light);
			return false;
		};

		// Sun slot processed inline: setup already happened; just mark its mask index.
		if (s_lights.Sun && s_lights.Lights[0].Light && s_lights.Lights[0].RedrawFrame) {
			ShadowField(s_lights.Lights[0].Light, maskIndex) = 0;
			doneLightCount++;
		}

		// Per-candidate Begin/EnableLight/End mutation loop. EnableLight may trigger
		// synchronous shadow render dispatches, so this zone captures both scheduler
		// and engine-side rendering work for chosen lights.
		{
			// Hold the graph lock shared for the whole loop so ResetScene can't null
			// ssn->portalGraph while ConvertLight/DisableLight/EnableLight deref it.
			// try_to_lock: skip the pass if a teardown holds it exclusive, rather than block.
			std::shared_lock<std::shared_mutex> graphLock(s_portalGraphMutex, std::try_to_lock);
			if (!graphLock.owns_lock())
				return false;
			if (IsPortalGraphTransitioning())  // re-check once; stable now under the lock
				return false;
			ZoneNamedN(zoneAtomic, "SCM::AtomicMutationLoop", true);
			if (s_refusedLights.size() > 512) {
				const std::uint32_t frame = globals::state ? globals::state->frameCountAtomic.load(std::memory_order_relaxed) : 0u;
				std::erase_if(s_refusedLights, [frame](const auto& kv) { return frame - kv.second.refusedFrame > 1; });
			}
			for (auto& c : candidates) {
				if (c.invalid) {
					// isUsableLight is the same gate the excess branch uses. Both
					// ConvertLight and DisableLight fan into virtually-dispatched
					// callees (ReturnShadowmaps), so a freed pointer must be skipped either way.
					if (!isUsableLight(c.light))
						continue;

					// allowConvert=c.invalidCamera so portal-occluded omnis fall to
					// Disable (cluster lighting has no portal-graph awareness).
					ZoneNamedN(zCvt, "SCM::Engine::convertOrDisable(invalid)", true);
					if (convertOrDisable(c.light, /*allowConvert=*/c.invalidCamera)) {
						s_schedDiag.converted_invalid++;
						// Re-validate first: a concurrent free could recycle c.light, and a
						// lodDimmer store would corrupt the new occupant's vtable -> CTD.
						if (SafeUsable(isUsableLight, c.light))
							RestoreZeroedLodDimmer(c.light);
					} else {
						s_schedDiag.disabled_invalid++;
						// Last use of the pointer, and off the convert list by now, so the engine files it as a shadow light.
						if (c.invalidPortal)
							RefileRefusedLight(c.light, ssn);
					}
					continue;
				}

				if (c.chosen) {
					int slot = findSlotForLight(c.light);
					if (slot < 0)
						continue;  // matches old behaviour: chosen-but-no-slot is a no-op
					if (slot == 0 && s_lights.Sun)
						continue;  // sun handled above

					auto& e = s_lights.Lights[slot];

					// Render-this-frame path is reserved for chosen point-light slots
					// (excludes converted slots). Sun-aware bound includes pool[ShadowLightCount].
					if (e.RedrawFrame && slot < s_lights.PointLightEnd(s_settings.ShadowLightCount)) {
						// A previous iteration's EnableLight may have transitively freed
						// this light via game-side scene mutations, so re-validate first.
						if (!SafeUsable(isUsableLight, e.Light)) {
							e.Light = nullptr;
							continue;
						}

						auto* lightSnapshot = e.Light;  // value snapshot for budget pairing
						s_budget.BeginLight(lightSnapshot, 0);
						// Gathered before the SEH region: a fault there would leave the projectile lock held.
						if (!globals::game::isVR && NeedsPose(e))
							MoverRootsThisPass();
						// EnableLight can null e.Light or free the BSShadowLight mid-call (then read
						// shadowMapCount from it) -> AV. SafeEnableAndValidate catches it (noinline SEH).
						bool stillUsable;
						{
							ZoneNamedN(zEnable, "SCM::Engine::EnableLight", true);
							s_cpuEnableUs.fetch_add(TimeUs([&] { stillUsable = SafeEnableAndValidate(e, camera, ssn, slot, ShouldPinShadowOrigin(e.Light, slot), isUsableLight); }), std::memory_order_relaxed);
							s_cpuEnableN.fetch_add(1, std::memory_order_relaxed);
						}
						if (!stillUsable)
							continue;
						s_budget.EndLight(lightSnapshot, 0);

						if (auto* nilight = e.Light->light.get())
							e.lastRenderedPos = ShadowOrigin(nilight);

						ShadowField(e.Light, maskIndex) = static_cast<uint32_t>(slot);
						doneLightCount++;
					}
					// Cached-shadow path (chosen + !RedrawFrame): do nothing here. The
					// non-redrawn light keeps its stale shadow map, re-inserted by the
					// GameSetShadowCasterSlot loop below. DisableLight here would invoke
					// ReturnShadowmaps, releasing cached data and producing visible flicker.
					continue;
				}

				if (c.excess) {
					if (!isUsableLight(c.light))
						continue;

					// All chosen lights have completed Begin/EnableLight/End by now, so
					// ReturnShadowmaps can only invalidate pointers we're no longer walking.
					ZoneNamedN(zCvt, "SCM::Engine::convertOrDisable(excess)", true);
					if (convertOrDisable(c.light, /*allowConvert=*/true))
						s_schedDiag.converted_excess++;
					else
						s_schedDiag.disabled_excess++;
					continue;
				}
			}
		}  // end SCM::AtomicMutationLoop
		return true;
	}

	static void ReinsertNonRedrawnLights(RE::ShadowSceneNode* ssn, RE::BSShadowLight* sunLight, const RE::NiCamera* camera)
	{
		ZoneScopedN("SCM::Scheduler::Reinsert");
		auto* shadowSceneNodeRT = &ssn->GetRuntimeData();
		// See IsLightAliveNow/IsVtableValid for the two-stage validity contract.
		auto isAliveNow = [shadowSceneNodeRT, sunLight](RE::BSShadowLight* l) -> bool {
			return IsLightAliveNow(shadowSceneNodeRT, sunLight, l);
		};
		auto isVtableValid = [](RE::BSShadowLight* l) -> bool {
			return IsVtableValid(l);
		};
		auto isUsableLight = [&](RE::BSShadowLight* l) -> bool {
			return isAliveNow(l) && isVtableValid(l);
		};

		// Non-redrawn chosen lights: insert at end of shadow caster array without
		// rendering. Re-rebuild the alive set: the atomic loop above may have
		// invalidated pointers (e.g. ConvertLight on excess), so skip entries no
		// longer in the scene to avoid dereferencing freed memory below.
		{
			ZoneNamedN(zonePostAtomic, "SCM::PostAtomicRevalidate", true);
			static std::vector<RE::BSShadowLight*> aliveAfterAtomic;
			CollectAliveShadowLights(ssn, sunLight, aliveAfterAtomic);
			std::erase_if(s_originPinDrift, [&](const auto& kv) {
				return !std::binary_search(aliveAfterAtomic.begin(), aliveAfterAtomic.end(), reinterpret_cast<RE::BSShadowLight*>(kv.first));
			});
			std::erase_if(s_warpGate, [&](const auto& kv) {
				return !std::binary_search(aliveAfterAtomic.begin(), aliveAfterAtomic.end(), reinterpret_cast<RE::BSShadowLight*>(kv.first));
			});

			int endIdx = (int)*GetAccumLightSlot();

			for (int i = 0; i < s_lights.Size; i++) {
				auto& e = s_lights.Lights[i];
				// Re-insert (without rendering) every chosen+!RedrawFrame light AND every
				// converted-slot light. PointLightEnd bound is sun-aware.
				if (e.Light && (!e.RedrawFrame || i >= s_lights.PointLightEnd(s_settings.ShadowLightCount))) {
					// Membership check uses the snapshot built above (aliveAfterAtomic
					// captures scene state for O(1) queries, since the atomic loop may have invalidated pointers).
					if (!std::binary_search(aliveAfterAtomic.begin(), aliveAfterAtomic.end(), e.Light)) {
						s_schedDiag.reconciliation_clears++;
						e.Clear();
						continue;
					}
					// A chosen light with LastDrawnFrame < 0 has no valid content in its
					// kSHADOWMAPS slice yet; skip it (still illuminates via cluster).
					if (i < s_lights.PointLightEnd(s_settings.ShadowLightCount) &&
						e.LastDrawnFrame < 0 &&
						!(s_lights.Sun && i == 0)) {
						s_schedDiag.first_render_skips++;
						continue;
					}

					// Sample the cached slice even on a geometry hash mismatch -- a 1-2
					// frame lag beats hash-gated flicker; the mismatch priority hint keeps
					// stale entries at the queue front so it self-corrects. GameSetShadowCasterSlot
					// calls Accumulate virtually; reuse isUsableLight's vtable guard.
					if (!isVtableValid(e.Light)) {
						e.Light = nullptr;
						continue;
					}
					GameSetShadowCasterSlot(ssn, e.Light, endIdx, 1);
					// Same hazard as the post-EnableLight site: the engine can free the
					// light during this call, so use isUsableLight, not just a null check.
					if (!e.Light || !SafeUsable(isUsableLight, e.Light))
						continue;
					// Mirrors EnableLight's mask bit for a demand-skipped light, or it
					// drops out of firstPersonShadowMask every skip frame (flicker).
					// Scoped like EnableLight: converted (i >= PointLightEnd) entries
					// never earn a bit either.
					if (camera && i < s_lights.PointLightEnd(s_settings.ShadowLightCount) &&
						endIdx < static_cast<int>(kShadowMaskBits) &&
						LightContainsCamera(e.Light->light.get(), camera)) {
						*GetShadowMask() |= 1u << endIdx;
					}
					endIdx += e.Light->shadowMapCount;
					ShadowField(e.Light, maskIndex) = static_cast<uint32_t>(i);

					// GameSetShadowCasterSlot overwrites shadowmapIndex with a sequential
					// counter, diverging from the stable index CopyShadowLightData/Prepass expect. Restore it to i.
					if (s_settings.ShadowLightCount > 4 && i < s_lights.PointLightEnd(s_settings.ShadowLightCount)) {
						// Sun (pool[0]) is skipped: it renders via the directional cascade
						// path, so its shadowmapIndex is unused.
						if (s_lights.Sun && i == 0)
							continue;
						if (globals::game::isVR) {
							for (auto& desc : e.Light->GetVRRuntimeData().shadowmapDescriptors)
								desc.shadowmapIndex = static_cast<uint32_t>(i);
						} else {
							for (auto& desc : e.Light->GetRuntimeData().shadowmapDescriptors)
								desc.shadowmapIndex = static_cast<uint32_t>(i);
						}
					}
				}
			}
		}
	}

	static void FinalizeFrameBookkeeping(RE::ShadowSceneNode* ssn, int doneLightCount)
	{
		ZoneScopedN("SCM::Scheduler::Finalize");
		// Update rolling redraw and budget statistics.
		{
			int redrawing = 0;
			int32_t consumed = 0;
			for (int i = 0; i < s_lights.Size; i++) {
				auto& e = s_lights.Lights[i];
				if (e.Light && e.RedrawFrame) {
					if (i != 0 || !s_lights.Sun)
						consumed += s_budget.GetCost(e.Light);
					redrawing++;
				}
			}
			s_redrawSum -= s_redrawHistory[s_redrawHistoryPos];
			s_redrawHistory[s_redrawHistoryPos] = redrawing;
			s_redrawSum += redrawing;
			s_redrawHistoryPos = (s_redrawHistoryPos + 1) % kRedrawHistorySize;

			s_budgetSum -= s_budgetHistory[s_budgetHistoryPos];
			s_budgetHistory[s_budgetHistoryPos] = consumed;
			s_budgetSum += consumed;
			s_budgetHistoryPos = (s_budgetHistoryPos + 1) % kRedrawHistorySize;
		}

		ssn->GetRuntimeData().firstPersonShadowMask = *GetShadowMask();
		*GetFrameLightCount() = static_cast<uint32_t>(doneLightCount);
	}

	static void EmitSchedulerDiagnostics(bool wantDiag)
	{
		ZoneScopedN("SCM::Scheduler::Diagnostics");
		// Tracy per-frame plots: scheduler counters (scm.*) + live config (cfg.*),
		// emitted together so a capture supports A/B queries without a rerun.
		{
			// Read + reset per-frame counters here, not inside TracyPlot's arg --
			// that expression is elided in non-Tracy builds, which would leak the counter.
			const uint32_t culledThisFrame = s_casterCullCount.exchange(0, std::memory_order_relaxed);
			if (culledThisFrame)
				s_casterCullTotal.fetch_add(culledThisFrame, std::memory_order_relaxed);
			const uint32_t poolDropsThisFrame = CullPoolExhaustionFix::dropCount.exchange(0, std::memory_order_relaxed);
			if (poolDropsThisFrame)
				s_cullPoolDropTotal.fetch_add(poolDropsThisFrame, std::memory_order_relaxed);
			const uint32_t reassignedThisFrame = s_hemisphereReassignCount.exchange(0, std::memory_order_relaxed);
			if (reassignedThisFrame)
				s_hemisphereReassignTotal.fetch_add(reassignedThisFrame, std::memory_order_relaxed);
			const uint32_t frontAppendsThisFrame = s_frontAppendCount.exchange(0, std::memory_order_relaxed);
			if (frontAppendsThisFrame)
				s_frontAppendTotal.fetch_add(frontAppendsThisFrame, std::memory_order_relaxed);
			const uint32_t backOnlyAppendsThisFrame = s_backOnlyAppendCount.exchange(0, std::memory_order_relaxed);
			if (backOnlyAppendsThisFrame)
				s_backOnlyAppendTotal.fetch_add(backOnlyAppendsThisFrame, std::memory_order_relaxed);
			const uint32_t hemisphereDropsThisFrame = s_hemisphereDropCount.exchange(0, std::memory_order_relaxed);
			if (hemisphereDropsThisFrame)
				s_hemisphereDropTotal.fetch_add(hemisphereDropsThisFrame, std::memory_order_relaxed);
			[[maybe_unused]] const uint32_t staticDraws = s_staticCasterDraws.exchange(0, std::memory_order_relaxed);
			[[maybe_unused]] const uint32_t dynamicDraws = s_dynamicCasterDraws.exchange(0, std::memory_order_relaxed);
			// Accumulated, not just plotted: publishes a running total for headless A/B diffing.
			const uint32_t bakesThisFrame = s_staticBakeCount.exchange(0, std::memory_order_relaxed);
			if (bakesThisFrame)
				s_staticBakeTotal.fetch_add(bakesThisFrame, std::memory_order_relaxed);

			// Sample slot occupancy at frame end (post-reconciliation).
			for (int i = 0; i < s_lights.Size; i++)
				if (s_lights.Lights[i].Light)
					s_schedDiag.slots_in_use++;

			// Publish the scheduling snapshot for headless inspection (devbench
			// inspect kind=llfshadows), under the lock so the listener thread reads a
			// consistent snapshot, then consume one dump-request pass.
			if (wantDiag) {
				SchedSnapshot snap;
				snap.valid = true;
				snap.frame = globals::state ? globals::state->frameCountAtomic.load(std::memory_order_relaxed) : 0u;
				snap.total = s_schedDiag.candidates_total;
				snap.chosen = s_schedDiag.candidates_chosen;
				snap.excess = s_schedDiag.candidates_excess;
				snap.invalidCamera = s_schedDiag.candidates_invalid_camera;
				snap.invalidPortal = s_schedDiag.candidates_invalid_portal;
				snap.invalidFrustum = s_schedDiag.candidates_invalid_frustum;
				snap.invalidLod = s_schedDiag.candidates_invalid_lod;
				snap.invalidOther = s_schedDiag.candidates_invalid_other;
				snap.slotsInUse = s_schedDiag.slots_in_use;
				snap.demoted.reserve(s_convertReason.size());
				for (const auto& [ptr, reason] : s_convertReason)
					snap.demoted.emplace_back(ptr, static_cast<uint8_t>(reason));
				snap.visibility = s_visAudit;
				const auto& slotInfos = GetSlotInfos();
				for (int i = s_lights.PointLightFirst(); i < s_lights.PointLightEnd(s_settings.ShadowLightCount); i++) {
					const auto& e = s_lights.Lights[i];
					if (!e.Light)
						continue;
					SchedSnapshot::SlotState st;
					st.index = i;
					st.light = reinterpret_cast<uintptr_t>(e.Light);
					st.importance = e.lastImportance;
					st.score = e.lastScore;
					st.desiredScale = e.desiredScale;
					st.budgetScale = e.budgetScale;
					st.pendingScale = e.pendingScale;
					st.renderedScale = e.renderedScale;
					const int32_t demandSlot = DemandSlotFor(e);
					st.demandMax = demandSlot >= 0 ? s_shadowDemand.maxLatest[demandSlot] : 0u;
					st.untouchedSamples = e.untouchedSamples;
					st.litMax = demandSlot >= 0 ? s_shadowDemand.litLatest[demandSlot] : 0u;
					st.litSum = demandSlot >= 0 ? s_shadowDemand.litSum[demandSlot] : 0u;
					st.litReason = demandSlot >= 0 ? s_shadowDemand.litReason[demandSlot] : 0u;
					st.litTile = demandSlot >= 0 ? s_shadowDemand.litTile[demandSlot] : 0u;
					st.litSmoothed = e.litSmoothed;
					st.litCapped = e.litCapped;
					st.redrawnThisFrame = e.RedrawFrame;
					st.schedDirty = e.schedDirty;
					st.dirtyStallFrames = e.dirtyStallFrames;
					st.redrawScore = e.RedrawScore;
					st.lastDrawnFrame = e.LastDrawnFrame;
					st.cameraHold = s_cameraHold.count(e.Light) > 0;
					st.geomListSize = static_cast<uint32_t>(e.Light->geomList.size());
					AtlasTileTexels tile{};
					if (GetSlotTileTexels(i, tile)) {
						st.tileX = tile.x;
						st.tileY = tile.y;
						st.tileSize = tile.size;
						st.tileContentValid = tile.contentValid;
					}
					{
						uint64_t staticHash = 0;
						GetSlotStaticState(i, staticHash, st.staticValid, &st.staticEmpty);
					}
					if (static_cast<size_t>(i) < slotInfos.size()) {
						const auto& rec = slotInfos[i];
						st.uploadRecorded = rec.valid;
						st.uploadParamY = rec.paramY;
						st.uploadRange = rec.range;
					}
					st.suppressed = IsSuppressed(reinterpret_cast<uintptr_t>(e.Light));
					if (auto* ni = e.Light->light.get()) {
						std::scoped_lock convLock(s_shadowConvertMutex);
						st.promoted = s_shadowConvert.count(ni) > 0;
					}
					snap.slots.push_back(st);
				}
				snap.baseTileTexels = s_initialShadowMapResolution > 0 ?
				                          static_cast<float>(s_initialShadowMapResolution) :
				                          2048.0f;
				snap.atlasDim = AtlasDim();
				snap.atlasCapacityCells = AtlasCapacityCells();
				snap.atlasOccupancy = AtlasOccupancy();
				snap.atlasVramBytes = AtlasVRAMBytes();
				const auto clearStats = GetAtlasClearStats();
				snap.atlasTileReallocs = clearStats.tileReallocs;
				snap.atlasOwnerInvalidations = clearStats.ownerInvalidations;
				snap.atlasAllocDenied = clearStats.allocDenied;
				snap.cullPoolDropsTotal = s_cullPoolDropTotal.load(std::memory_order_relaxed);
				snap.casterCullDropsTotal = s_casterCullTotal.load(std::memory_order_relaxed);
				snap.hemisphereReassignTotal = s_hemisphereReassignTotal.load(std::memory_order_relaxed);
				snap.frontAppendTotal = s_frontAppendTotal.load(std::memory_order_relaxed);
				snap.backOnlyAppendTotal = s_backOnlyAppendTotal.load(std::memory_order_relaxed);
				snap.hemisphereDropTotal = s_hemisphereDropTotal.load(std::memory_order_relaxed);
				snap.passlessCasterSkipTotal = s_passlessCasterSkipTotal.load(std::memory_order_relaxed);
				snap.flameHolderSkipTotal = s_flameHolderSkipTotal.load(std::memory_order_relaxed);
				for (int reason = 1; reason < 5; ++reason)
					snap.passlessCasterSkipByReason[reason] = s_passlessCasterSkipByReason[reason].load(std::memory_order_relaxed);
				if (const uint32_t n = s_cpuAccumN.exchange(0, std::memory_order_relaxed))
					snap.cpuAccumUsAvg = static_cast<uint32_t>(s_cpuAccumUs.exchange(0, std::memory_order_relaxed) / n);
				if (const uint32_t n = s_cpuSubmitN.exchange(0, std::memory_order_relaxed))
					snap.cpuSubmitUsAvg = static_cast<uint32_t>(s_cpuSubmitUs.exchange(0, std::memory_order_relaxed) / n);
				if (const uint32_t n = s_cpuEnableN.exchange(0, std::memory_order_relaxed))
					snap.cpuEnableUsAvg = static_cast<uint32_t>(s_cpuEnableUs.exchange(0, std::memory_order_relaxed) / n);
				snap.originPinnedLights = static_cast<uint32_t>(s_originPinDrift.size());
				snap.warpsRun = s_warpsRun.load(std::memory_order_relaxed);
				snap.warpsSkippedSubPixel = s_warpsSkippedSubPixel.load(std::memory_order_relaxed);
				snap.warpsSkippedOffscreen = s_warpsSkippedOffscreen.load(std::memory_order_relaxed);
				snap.warpsSkippedNoDemand = s_warpsSkippedNoDemand.load(std::memory_order_relaxed);
				snap.avgLightCostUs = s_budget.GetAverageCostUs();
				snap.avgRedrawsPerFrame = static_cast<float>(s_redrawSum) / static_cast<float>(kRedrawHistorySize);
				snap.staticBakesTotal = s_staticBakeTotal.load(std::memory_order_relaxed);
				snap.passGuardChecksTotal = s_passGuardChecksTotal.load(std::memory_order_relaxed);
				snap.passGuardCycleSkipsTotal = s_passGuardCycleSkipsTotal.load(std::memory_order_relaxed);
				snap.passGuardFaultSkipsTotal = s_passGuardFaultSkipsTotal.load(std::memory_order_relaxed);
				snap.passGuardCapExceededTotal = s_passGuardCapExceededTotal.load(std::memory_order_relaxed);
				snap.passGuardCycleRepairsTotal = s_passGuardCycleRepairsTotal.load(std::memory_order_relaxed);
				snap.staleAccumulatesTotal = s_staleAccumulateTotal.load(std::memory_order_relaxed);
				snap.staleAfterRenderSkipTotal = s_staleAfterRenderSkipTotal.load(std::memory_order_relaxed);
				snap.stalePassClearsTotal = s_stalePassClearsTotal.load(std::memory_order_relaxed);
				static_assert(std::extent_v<decltype(snap.renderSkipsByReason)> == kRenderSkipReasonCount);
				for (size_t i = 0; i < kRenderSkipReasonCount; ++i)
					snap.renderSkipsByReason[i] = s_renderSkipByReason[i].load(std::memory_order_relaxed);
				snap.passRegChecksTotal = s_passRegChecksTotal.load(std::memory_order_relaxed);
				snap.passRegRingsTotal = s_passRegRingsTotal.load(std::memory_order_relaxed);
				snap.stalePromotedTotal = s_stalePromotedTotal.load(std::memory_order_relaxed);
				snap.passGuardRepairsPromotedTotal = s_passGuardRepairsPromotedTotal.load(std::memory_order_relaxed);
				snap.passRegRingsPromotedTotal = s_passRegRingsPromotedTotal.load(std::memory_order_relaxed);
				for (size_t i = 0; i < std::size(snap.splitAccumByMode); ++i)
					snap.splitAccumByMode[i] = s_splitAccumByMode[i].load(std::memory_order_relaxed);
				for (size_t i = 0; i < std::size(snap.moverWalkByOutcome); ++i)
					snap.moverWalkByOutcome[i] = s_moverWalkByOutcome[i].load(std::memory_order_relaxed);
				snap.splitLatchMismatchTotal = s_splitLatchMismatchTotal.load(std::memory_order_relaxed);
				snap.splitLatchWindowTotal = s_splitLatchWindowTotal.load(std::memory_order_relaxed);
				snap.splitLatchRetryTotal = s_splitLatchRetryTotal.load(std::memory_order_relaxed);
				snap.splitWastedBakesTotal = s_splitWastedBakeTotal.load(std::memory_order_relaxed);
				snap.scalePromotionRedraws = s_scalePromotionRedraws.load(std::memory_order_relaxed);
				snap.scaleDemotionRedrawsAvoided = s_scaleDemotionRedrawsAvoided.load(std::memory_order_relaxed);
				snap.scalePromotionRedundantAvoided = s_scalePromotionRedundantAvoided.load(std::memory_order_relaxed);
				snap.convertReEnableRun = s_convertReEnableRun.load(std::memory_order_relaxed);
				snap.convertReEnableSkipped = s_convertReEnableSkipped.load(std::memory_order_relaxed);
				snap.convertReEnableToleranceSkipped = s_convertReEnableToleranceSkipped.load(std::memory_order_relaxed);
				{
					std::shared_lock convertLock(s_normalConvertMutex);
					snap.convertedLights = static_cast<uint32_t>(s_normalConvert.size());
					for (const auto& converted : s_normalConvert)
						snap.convertedStrictLights += (converted.light && converted.light->portalStrict) ? 1u : 0u;
				}
				snap.cellResetsTotal = s_cellResetTotal.load(std::memory_order_relaxed);
				snap.sleepSkips = s_schedDiag.sleep_skips;
				snap.sleepSkipsTotal = s_sleepSkipTotal.load(std::memory_order_relaxed);
				snap.demandSkips = s_schedDiag.demand_skips;
				snap.demandSkipsTotal = s_demandSkipTotal.load(std::memory_order_relaxed);
				snap.playerProtected = s_schedDiag.player_protected;
				snap.playerProtectedTotal = s_playerProtectedTotal.load(std::memory_order_relaxed);
				snap.playerForcedPastBudget = s_schedDiag.player_forced_past_budget;
				snap.playerForcedPastBudgetTotal = s_playerForcedPastBudgetTotal.load(std::memory_order_relaxed);
				snap.playerProtectedExcess = s_schedDiag.player_protected_excess;
				snap.playerProtectedExcessTotal = s_playerProtectedExcessTotal.load(std::memory_order_relaxed);
				snap.alphaGroupPeak = AlphaGeometryGroupCeilingFix::peak.load(std::memory_order_relaxed);
				snap.alphaGroupDrops = AlphaGeometryGroupCeilingFix::drops.load(std::memory_order_relaxed);
				snap.frustumAuditCandidates = s_schedDiag.frustum_audit_candidates;
				snap.frustumAuditKeptOut = s_schedDiag.frustum_audit_kept_out;
				snap.frustumAuditSuspects = s_schedDiag.frustum_audit_suspects;
				snap.demandSlotted = s_schedDiag.demand_slotted;
				snap.demandZero = s_schedDiag.demand_zero;
				snap.demandSubTap = s_schedDiag.demand_sub_tap;
				snap.demandSkipEligible = s_schedDiag.demand_skip_eligible;
				snap.demandSwapIn = s_schedDiag.demand_swap_in;
				snap.convertReEnableToleranceSkipped = s_convertReEnableToleranceSkipped.load(std::memory_order_relaxed);
				snap.demandSwapInAboveEps = s_schedDiag.demand_swap_in_above_eps;
				snap.demandRedrawsSaved = s_schedDiag.demand_redraws_saved;
				snap.demandBudgetSaturated = s_schedDiag.demand_budget_saturated;
				// The demand penalty already does part of DemandSkipCandidate's job
				// via the sort, so every Q2 reading is only interpretable alongside
				// the config it was taken under.
				snap.demandPhase1Enabled = true;
				snap.demandSkipActive = s_settings.SkipZeroDemandRedraw;
				snap.demandSkipEligibleTotal = s_demandSkipEligibleTotal.load(std::memory_order_relaxed);
				snap.demandSwapInTotal = s_demandSwapInTotal.load(std::memory_order_relaxed);
				snap.demandRedrawsSavedTotal = s_demandRedrawsSavedTotal.load(std::memory_order_relaxed);
				snap.stallMax = s_schedDiag.stall_max;
				snap.stallWorstSlot = s_schedDiag.stall_worst_slot;
				snap.demandRatio = s_schedDiag.demand_ratio;
				{
					std::scoped_lock lock(s_schedSnapshotMutex);
					s_schedSnapshot = std::move(snap);
				}
				if (s_schedDumpFrames.load(std::memory_order_relaxed) > 0)
					s_schedDumpFrames.fetch_sub(1, std::memory_order_relaxed);
			}

			TracyPlot("scm.candidates.total", (int64_t)s_schedDiag.candidates_total);
			TracyPlot("scm.candidates.chosen", (int64_t)s_schedDiag.candidates_chosen);
			TracyPlot("scm.candidates.excess", (int64_t)s_schedDiag.candidates_excess);
			TracyPlot("scm.candidates.invalid_camera", (int64_t)s_schedDiag.candidates_invalid_camera);
			TracyPlot("scm.candidates.invalid_portal", (int64_t)s_schedDiag.candidates_invalid_portal);
			TracyPlot("scm.candidates.invalid_frustum", (int64_t)s_schedDiag.candidates_invalid_frustum);
			TracyPlot("scm.candidates.invalid_lod", (int64_t)s_schedDiag.candidates_invalid_lod);
			TracyPlot("scm.candidates.invalid_other", (int64_t)s_schedDiag.candidates_invalid_other);
			TracyPlot("scm.converted.invalid", (int64_t)s_schedDiag.converted_invalid);
			TracyPlot("scm.converted.excess", (int64_t)s_schedDiag.converted_excess);
			TracyPlot("scm.disabled.invalid", (int64_t)s_schedDiag.disabled_invalid);
			TracyPlot("scm.disabled.excess", (int64_t)s_schedDiag.disabled_excess);
			TracyPlot("scm.reconciliation.clears", (int64_t)s_schedDiag.reconciliation_clears);
			TracyPlot("scm.slots.in_use", (int64_t)s_schedDiag.slots_in_use);
			TracyPlot("scm.first_render_skips", (int64_t)s_schedDiag.first_render_skips);
			TracyPlot("scm.sleep_skips", (int64_t)s_schedDiag.sleep_skips);
			TracyPlot("scm.player.protected", (int64_t)s_schedDiag.player_protected);
			TracyPlot("scm.player.forced_past_budget", (int64_t)s_schedDiag.player_forced_past_budget);
			TracyPlot("scm.player.protected_excess", (int64_t)s_schedDiag.player_protected_excess);
			TracyPlot("scm.demand_skips", (int64_t)s_schedDiag.demand_skips);
			TracyPlot("scm.alpha_groups", (int64_t)AlphaGeometryGroupCeilingFix::peak.load(std::memory_order_relaxed));
			TracyPlot("scm.demand.skip_eligible", (int64_t)s_schedDiag.demand_skip_eligible);
			TracyPlot("scm.demand.swap_in", (int64_t)s_schedDiag.demand_swap_in);
			TracyPlot("scm.demand.swap_in_above_eps", (int64_t)s_schedDiag.demand_swap_in_above_eps);
			TracyPlot("scm.demand.redraws_saved", (int64_t)s_schedDiag.demand_redraws_saved);
			TracyPlot("scm.demand.zero", (int64_t)s_schedDiag.demand_zero);
			TracyPlot("scm.demand.sub_tap", (int64_t)s_schedDiag.demand_sub_tap);
			TracyPlot("scm.frustum_audit.suspects", (int64_t)s_schedDiag.frustum_audit_suspects);
			TracyPlot("scm.redraw.stall_max", (int64_t)s_schedDiag.stall_max);
			TracyPlot("scm.redraw.stall_over", (int64_t)s_schedDiag.stall_over_threshold);
			TracyPlot("scm.redraw.demand_ratio", (double)s_schedDiag.demand_ratio);

			// Live config plots — record the *current* settings on each frame so
			// a single capture spanning a settings change captures both sides.
			TracyPlot("cfg.ShadowLightCount", (int64_t)s_settings.ShadowLightCount);
			TracyPlot("cfg.MaxRedrawPerFrame", (int64_t)s_settings.MaxRedrawPerFrame);
			TracyPlot("cfg.ConvertExcessToNormal", (int64_t)(s_settings.ConvertExcessToNormal ? 1 : 0));
			TracyPlot("cfg.Enabled", (int64_t)(s_settings.Enabled ? 1 : 0));
			TracyPlot("cfg.RedrawBudgetMs", (double)s_settings.RedrawBudgetMs);
			TracyPlot("cfg.CasterCullAngularMin", (double)s_settings.CasterCullAngularMin);
			TracyPlot("scm.casters_culled", (int64_t)culledThisFrame);
			TracyPlot("scm.cull_pool_drops", (int64_t)poolDropsThisFrame);
			TracyPlot("scm.casters_static", (int64_t)staticDraws);
			TracyPlot("scm.casters_dynamic", (int64_t)dynamicDraws);
			TracyPlot("scm.static_bakes", (int64_t)bakesThisFrame);

			if (s_shadowDemand.instrumentation)
				EmitDemandAuditLog(*globals::game::frameCounter);
		}
	}

	/// Farthest a light may stand from where its slot last drew it and still count as the same light across a cell-grid shift.
	constexpr float kCellShiftSameLightSq = 64.0f * 64.0f;

	/// True for a light that keeps its slot through a cell-grid shift: it owns a slot, is still an active shadow light and stands
	/// where that slot last drew it, so an address the shift recycled for another light does not inherit its camera history.
	static bool KeepsSlotThroughCellShift(RE::ShadowSceneNode* a_ssn, const RE::BSShadowLight* a_light)
	{
		if (!a_ssn)
			return false;
		const auto& alive = a_ssn->GetRuntimeData().activeShadowLights;
		if (std::ranges::none_of(alive, [a_light](const auto& sp) { return sp.get() == a_light; }))
			return false;
		for (int i = 0; i < s_lights.Size; i++) {
			const auto& e = s_lights.Lights[i];
			if (e.Light != a_light)
				continue;
			const auto* ni = a_light->light.get();
			return ni && ni->world.translate.GetSquaredDistance(e.lastRenderedPos) <= kCellShiftSameLightSq;
		}
		return false;
	}

	void ScheduleShadowCasters()
	{
		ZoneScopedN("SCM::ScheduleShadowCasters");
		// Per-frame diagnostic counters; emitted via TracyPlot at function exit.
		s_schedDiag = SchedDiagCounters{};
		// VR calls CalculateAndDrawShadowCasterLights twice per frame (once per
		// eye). Block the second call: s_lights isn't reentrancy-safe.
		static std::atomic<bool> s_inSchedule{ false };
		if (s_inSchedule.exchange(true, std::memory_order_acquire))
			return;
		struct Guard
		{
			~Guard()
			{
				ReleaseMoverRootsOfPass();
				s_inSchedule.store(false, std::memory_order_release);
			}
		} guard;

		// Marks a genuine attempt, ahead of every early return below -- an early
		// return leaves s_cameraHoldGeneration behind, correctly marking the hold
		// set stale for this frame's readers instead of silently reusing an older one.
		++s_scheduleGeneration;
		s_hasWorldCamera = false;

		// Advance once per frame, before accumulate and render-split, so a caster
		// classifies identically across both (a mid-frame bump would double-count).
		if (++s_casterClassEpoch % 300 == 0) {
			std::erase_if(s_casterMobility,
				[](const auto& kv) { return s_casterClassEpoch - kv.second.lastEpoch > 300; });
			std::erase_if(s_ownerMotion,
				[](const auto& kv) { return MovingUntil(kv.second, s_casterClassEpoch) <= s_casterClassEpoch; });
			// Split state keys dead lights until this cap; rebuilds harmlessly.
			PruneIfOversized(s_splitState, 512);
		}

		// VR display guard: skip scheduling when the HMD display is not active.
		if (globals::game::isVR && !GetVRDrawShadows())
			return;

		auto* ssn = GetShadowSceneNode();
		auto* camera = GetWorldCamera();
		if (!ssn || !camera)
			return;

		// Pause while the interior portal graph is mid-rebuild (cell transition).
		if (IsPortalGraphTransitioning())
			return;

		// Exclusive against ShadowCasterManager::Update's pool resize (a settings
		// change can delete[]/new[] s_lights.Lights concurrently); held for the whole
		// pass so every s_lights.Lights[slot] access sees a consistent pointer/Size pair.
		std::shared_lock poolLock(s_lightsPoolMutex);

		// Drain a pending teardown reset before touching any slot, then SKIP this pass:
		// ClearLightArrays frees the lights but doesn't shrink activeShadowLights, so
		// scoring it now touches freed memory. Load-bearing: don't remove this return.
		if (s_pendingSessionReset.exchange(false, std::memory_order_acquire)) {
			s_lastPlayerMotionFrame = -1;
			s_playerWasMoving = false;
			ForgetPlayerPose();
			s_actorPoses.clear();
			s_everHadShadow.clear();
			s_fadedOutLights.clear();
			s_lastValidFrame.clear();
			ResetSession();
			return;
		}

		// Drain a pending cell-grid shift. Slots stay owned (unlike the session reset
		// above), so this doesn't skip the pass -- it only drops caches keyed on
		// caster geometry identity, which a cell swap can silently recycle.
		if (s_pendingCellReset.exchange(false, std::memory_order_acquire)) {
			s_cellResetTotal.fetch_add(1, std::memory_order_relaxed);
			s_casterMobility.clear();
			s_ownerMotion.clear();
			s_everHadShadow.clear();  // a cell swap recycles NiLight addresses
			s_fadedOutLights.clear();
			std::erase_if(s_lastValidFrame, [ssn](const auto& kv) { return !KeepsSlotThroughCellShift(ssn, kv.first); });
			s_splitState.clear();  // bakeQueued defaults true: every light re-bakes
			ShadowCasterManager::InvalidateAllStaticBakes();
		}

		// Hold a strong ref to every active shadow light: a concurrent bulk cell-teardown
		// (ReleaseChildren, bypassing our RemoveLight hook) can free one mid-pass, and a
		// later write through the stale raw pointer corrupts the recycled occupant's vtable -> CTD.
		std::vector<RE::NiPointer<RE::BSShadowLight>> heldRefs;
		{
			auto& alive = ssn->GetRuntimeData().activeShadowLights;
			heldRefs.reserve(alive.size() + 1);
			for (auto& sp : alive)
				if (sp)
					heldRefs.push_back(sp);
		}

		// Couple the shadow-cull distance to the light fade before UpdateCamera
		// reads the cached square. No-op unless MatchShadowToLightFade is enabled.
		ApplyShadowToLightFadeMatch();

		// Maintain demotion diagnostics only when something can read them (open settings
		// menu or a recent devbench dump), keeping the per-light hash churn off the hot path.
		const bool wantDiag = Menu::GetSingleton()->IsEnabled ||
		                      s_schedDumpFrames.load(std::memory_order_relaxed) > 0;
		s_casterCountersEnabled.store(wantDiag, std::memory_order_relaxed);

		// Do NOT clear shadowLightsAccum or reset the slot counter here:
		// ResetCalculatedShadowCasterLights (called before this hook) already did that
		// and installed the sun at slot 0; re-clearing wipes the sun's cascade.

		s_budget.Begin(0);

		RE::BSShadowLight* sunLight = SetupSunLight(ssn);

		ScrubFocusShadowFlags(ssn);

		*GetSunPtr() = 0;

		// ---- Score all candidate lights ----
		// Reuse a static vector so we don't allocate per frame -- the candidate
		// list is the same shape size each call (a few hundred lights at most).
		static std::vector<CandidateLight> candidates;

		// Shadow draws can bind a different view between scheduling and the warp decision.
		s_hasWorldCamera = Util::GetWorldCameraData(s_worldCamera);
		ScoreShadowCandidates(ssn, camera, sunLight, candidates);

		{
			// Validation, redraw-interval scoring, and RedrawFrame marking dominate
			// this function's runtime (98%+), so a dedicated zone scopes it separately.
			ZoneNamedN(zoneValBudget, "SCM::ValidateAndScheduleBudget", true);

			ValidateCandidates(camera, wantDiag, candidates);

			UpdatePoolMembership(ssn, sunLight, candidates);

			if (ShadowMeshExclusions::ConsumeShadowRefresh()) {
				const auto end = std::min(s_lights.Size, s_lights.PointLightEnd(s_settings.ShadowLightCount));
				for (int slot = s_lights.PointLightFirst(); slot < end; ++slot) {
					auto& entry = s_lights.Lights[slot];
					if (entry.Light && !entry.Light->GetIsParabolicLight())
						continue;
					FreeSlotTile(slot);
					s_splitState.erase(entry.Light);
					entry.LastDrawnFrame = FrameAfterCasterRefresh(entry.LastDrawnFrame);
					entry.lastGeomHash = 0;
				}
			}

			double budget = ComputeRedrawBudget();
			s_redrawnLightsThisFrame = 0;
			s_totalShadowLightsThisFrame = s_settings.ShadowLightCount;
			RunShadowRedrawScheduleLoop(camera, budget);
		}

		TrackRedrawStallStats();

		int doneLightCount = 0;
		if (!RunAtomicMutationLoop(ssn, camera, sunLight, candidates, doneLightCount))
			return;

		ReinsertNonRedrawnLights(ssn, sunLight, camera);

		FinalizeFrameBookkeeping(ssn, doneLightCount);

		EmitSchedulerDiagnostics(wantDiag);
	}

	// Render hook: replaces RenderActiveShadowCasterLights. Iterates s_lights
	// and calls Render() on lights flagged RedrawFrame.

	void RenderScheduledShadowLights()
	{
		AuditStaleAccumulates();

		// A teardown landing between schedule and this pass would flush a freed
		// accumulator -> AV in BSBatchRenderer. Skip while a reset is pending; only
		// LOAD here, never exchange, or s_lights would never reset (ScheduleShadowCasters owns the drain).
		if (s_pendingSessionReset.load(std::memory_order_acquire)) {
			NoteRenderSkipped(RenderSkipReason::SessionReset);
			return;
		}

		// Pause during portal-graph rebuild: BSShadowLight::Render walks portal
		// culling that derefs ssn->portalGraph.
		if (IsPortalGraphTransitioning()) {
			NoteRenderSkipped(RenderSkipReason::PortalTransition);
			return;
		}

		// Exclusive against ShadowCasterManager::Update's pool resize; see the matching
		// lock in ScheduleShadowCasters for why it must cover the whole pass.
		std::shared_lock poolLock(s_lightsPoolMutex);

		// Reader side of the teardown serialization: ClearLightArrays must not free
		// lights/passes while this pass iterates them. Counter (not a shared_mutex)
		// so nested engine re-entry on this thread stays defined.
		if (s_teardownWaiting.load(std::memory_order_acquire)) {
			NoteRenderSkipped(RenderSkipReason::TeardownWaiting);
			return;
		}
		s_shadowFlushReaders.fetch_add(1, std::memory_order_acq_rel);
		struct FlushReaderGuard
		{
			~FlushReaderGuard() { s_shadowFlushReaders.fetch_sub(1, std::memory_order_acq_rel); }
		} flushReaderGuard;
		if (s_teardownWaiting.load(std::memory_order_acquire)) {
			NoteRenderSkipped(RenderSkipReason::TeardownRace);
			return;  // teardown won the race between our check and increment
		}

		// Atlas resource creation happens here at the pass boundary so
		// readiness cannot flip between draws of the same frame.
		UpdateAtlas();

		// Atlas rank budget: in importance order, each light gets the biggest class
		// that still leaves a quarter cell for every lower-ranked light; without it,
		// first arrivals hoard full tiles and later lights get no tile at all. Skips
		// on a stale hold-set frame -- next fresh frame re-ranks.
		if (AtlasActive() && s_cameraHoldGeneration == s_scheduleGeneration) {
			static std::vector<LightEntry*> ranked;
			ranked.clear();
			for (int i = s_lights.PointLightFirst(); i < s_lights.PointLightEnd(s_settings.ShadowLightCount); i++)
				if (s_lights.Lights[i].Light && !s_cameraHold.count(s_lights.Lights[i].Light))
					// Held lights excluded here so only actively-scheduled lights compete.
					ranked.push_back(&s_lights.Lights[i]);
			// Two-key rank: geometry picks the class band, priority orders within it;
			// score jitter can never reorder across bands, keeping tile assignments cache-stable.
			std::sort(ranked.begin(), ranked.end(),
				[](const LightEntry* a, const LightEntry* b) {
					if (a->desiredScale != b->desiredScale)
						return a->desiredScale > b->desiredScale;
					return a->lastScore > b->lastScore;
				});
			uint32_t cellsLeft = AtlasCapacityCells();
			uint32_t remaining = static_cast<uint32_t>(ranked.size());
			for (auto* e : ranked) {
				remaining--;
				float scale = e->desiredScale;
				while (scale > kTileScaleFloor &&
					   (cellsLeft < CellsForScale(scale) || cellsLeft - CellsForScale(scale) < remaining))
					scale *= 0.5f;
				e->budgetScale = scale;
				// No demotion hold: holding pendingScale above budget target
				// reproducibly crashes the engine batch renderer -- root-cause
				// before reintroducing. Promotion hold IS safe (avoids flicker).
				if (e->desiredScale > e->pendingScale) {
					if (e->promoteStreak < kPromoteStreakFrames)
						e->promoteStreak++;
				} else if (e->promoteStreak > 0) {
					e->promoteStreak--;
				}
				float target = std::min(e->desiredScale, scale);
				if (target > e->pendingScale && e->promoteStreak < kPromoteStreakFrames)
					target = e->pendingScale;  // not enough sustained desire yet
				e->pendingScale = target;
				cellsLeft -= std::min(cellsLeft, CellsForScale(scale));
			}
		}

		// VR: RenderActiveShadowCasterLights normally saves+clears g_drawStereo, then
		// restores it. Without this, each hemisphere render doubles for both eyes -> 4-quadrant texture.
		bool savedStereo = false;
		if (globals::game::isVR) {
			savedStereo = *globals::game::drawStereo;
			*globals::game::drawStereo = false;
		}

		ZoneScopedN("SCM::RenderScheduledShadowLights");
		CS_GPU_PASS("SCM::RenderScheduledShadowLights");
		const Hooks::ParaboloidClipScope paraboloidClip;

		s_budget.Begin(1);
		s_budget.BeginRenderBatch();

		uint32_t tmp = 0;
		// Sun first: writes cascade depth maps to kSHADOWMAPS_ESRAM. Vanilla
		// RenderActiveShadowCasterLights dispatches this via the same vtable walk we
		// replaced with this loop, so sun.Render must be called explicitly here.
		// Without this, exterior scenes render with no sun shadow.
		if (s_lights.Sun && s_lights.Lights[0].Light &&
			!s_pendingSessionReset.load(std::memory_order_acquire)) {
			ZoneNamedN(zSun, "SCM::Render::Sun", true);
			CS_GPU_PASS("SCM::Render::Sun");
			s_budget.BeginLight(s_lights.Lights[0].Light, 1);
			RenderLightGuarded(s_lights.Lights[0].Light, tmp);
			s_budget.EndLight(s_lights.Lights[0].Light, 1);
		}

		// Point lights from PointLightFirst onwards; skips slot 0 (sun) and includes
		// the highest point-light slot when Sun=true.
		{
			ZoneNamedN(zPoint, "SCM::Render::PointLights", true);
			CS_GPU_PASS("SCM::Render::PointLights");
			for (int i = s_lights.PointLightFirst(); i < s_lights.PointLightEnd(s_settings.ShadowLightCount); i++) {
				// A teardown can begin mid-pass; ClearLightArrays sets the flag before
				// freeing, so bailing here narrows the window to a single in-flight Render call.
				if (s_pendingSessionReset.load(std::memory_order_acquire))
					break;
				auto& e = s_lights.Lights[i];
				if (!e.Light || !e.RedrawFrame)
					continue;
				const CarriedShadowScope carriedShadow(CarrierBody(e.Light) != nullptr);
				bool keepPriorContent = false;
				bool emptyRender = false;
				if (AtlasActive()) {
					auto* split = StaticAtlasReady() ? &s_splitState[e.Light] : nullptr;
					const bool useSplit = split && !split->splitExcluded && !split->fullThisFrame;
					AtlasTileTexels live{};
					const bool resizeAfterComposite = useSplit && !split->bakeThisFrame &&
					                                  !SlotTileFits(i, e.pendingScale) && GetSlotTileTexels(i, live) && live.contentValid;
					// Tile before raster: (re)size for the pending class and rect-clear
					// once per redraw -- the paraboloid halves share the tile, so
					// clearing inside the cascade would wipe the first half.
					if (!resizeAfterComposite && !EnsureSlotTile(i, e.pendingScale)) {
						// Atlas exhausted even at the quarter class: raster must still run --
						// EnableLight already registered this light's passes, and an unconsumed
						// group is freed-but-not-unlinked at frame end. The viewport hook
						// collapses a tile-less raster to zero size, so this draws nothing.
						s_budget.BeginLight(e.Light, 1);
						s_cpuSubmitUs.fetch_add(TimeUs([&] { RenderLightGuarded(e.Light, tmp); }), std::memory_order_relaxed);
						s_cpuSubmitN.fetch_add(1, std::memory_order_relaxed);
						s_budget.EndLight(e.Light, 1);
						// This frame bailed before running the bake EnableLight already
						// armed -- restore bakeQueued so it retries instead of being lost.
						if (auto it = s_splitState.find(e.Light); it != s_splitState.end() && it->second.bakeThisFrame)
							it->second.bakeQueued = true;
						continue;
					}
					// On a bake frame, render the static subset into the cache atlas;
					// otherwise copy the cache into the tile and composite movers over it.
					if (useSplit) {
						SplitState& st = *split;
						if (st.bakeThisFrame) {
							ZoneNamedN(zBake, "SCM::Render::StaticBake", true);
							s_staticPassActive.store(true, std::memory_order_relaxed);
							ClearStaticSlotTile(i);
							s_budget.BeginLight(e.Light, 1);
							bool rendered = true;
							s_cpuSubmitUs.fetch_add(TimeUs([&] { rendered = RenderLightGuarded(e.Light, tmp); }), std::memory_order_relaxed);
							s_cpuSubmitN.fetch_add(1, std::memory_order_relaxed);
							s_staticPassActive.store(false, std::memory_order_relaxed);
							// A skipped bake leaves the static tile blank: drop the slot's static cache and re-arm.
							if (rendered) {
								MarkSlotStaticRendered(i, st.pendingHash, st.bakeSawStatic);  // atlas slot = source of truth
								st.bakeInvProjValid = GetLightProjection(e.Light, st.bakeProj, st.bakeInvProj) &&
								                      GetShadowCameraPos(e.Light, st.bakeCameraPos);
								st.bakeEpoch = s_casterClassEpoch;
								st.bakeStale = false;
							} else
								InvalidateSlotStaticBake(i);
							st.bakeThisFrame = false;
							if (!rendered) {
								st.bakeQueued = true;
								s_budget.EndLight(e.Light, 1);
								continue;
							}
							// Keep last frame's complete live content on bake frames -- copying
							// the fresh static-only bake in flashed a mover-less shadow for one
							// frame. Only a tile with no valid content takes the copy.
							AtlasTileTexels bakeTile{};
							const bool liveHasContent = GetSlotTileTexels(i, bakeTile) && bakeTile.contentValid;
							// A bake that captured nothing is a blank rect: seeding a fresh
							// tile from it would advertise a flat tile as content.
							if (!liveHasContent && st.bakeSawStatic)
								SeedLiveTileFromStatic(i, e.Light, st);
							s_budget.EndLight(e.Light, 1);
							if (liveHasContent || st.bakeSawStatic) {
								e.renderedScale = e.pendingScale;
								// Live content unchanged this frame: never swap a staged promotion in on a bake.
								MarkSlotTileRendered(i, false);
							}
							continue;
						}
						{
							// Re-check bake validity AT COMPOSITE TIME: mode selection ran before
							// per-frame owner reconciliation, so a reassigned slot can reach here
							// holding the PREVIOUS light's bake, compositing a different light's
							// shadow. Movers-only for one frame beats that; the queued bake heals it.
							uint64_t compositeHash = 0;
							bool compositeValid = false;
							bool compositeEmpty = false;
							GetSlotStaticState(i, compositeHash, compositeValid, &compositeEmpty);
							// Real content = a non-blank static seed, or movers this frame.
							// Neither means this frame draws a flat tile: hold prior content instead.
							const bool composedContent =
								(compositeValid && !compositeEmpty) || st.sawDynamicLastAccum;
							AtlasTileTexels liveTile{};
							const bool compositeKeepPrior = !composedContent &&
							                                GetSlotTileTexels(i, liveTile) && liveTile.contentValid;
							s_budget.BeginLight(e.Light, 1);
							bool seedWarped = false;
							if (compositeValid) {
								if (!compositeKeepPrior)
									seedWarped = SeedLiveTileFromStatic(i, e.Light, st);  // seed the tile with cached static depth
							} else {
								if (!compositeKeepPrior)
									ClearSlotTile(i);
								st.bakeQueued = true;
							}
							bool rendered = true;
							s_cpuSubmitUs.fetch_add(TimeUs([&] { rendered = RenderLightGuarded(e.Light, tmp); }), std::memory_order_relaxed);  // composite movers on top (no clear)
							s_cpuSubmitN.fetch_add(1, std::memory_order_relaxed);
							s_budget.EndLight(e.Light, 1);
							// A reprojected seed already has this redraw's pose, the matrix it is sampled with does not.
							if (!rendered && (!compositeValid || seedWarped) && !compositeKeepPrior)
								InvalidateSlotTileContent(i);
							// A movers-only frame (invalid seed) must not swap a staged promotion
							// in: keep sampling the old complete tile until a seeded composite lands.
							if (rendered && !compositeKeepPrior && composedContent) {
								if (!resizeAfterComposite)
									e.renderedScale = e.pendingScale;
								MarkSlotTileRendered(i, compositeValid, *globals::game::frameCounter);
							}
							if (resizeAfterComposite) {
								// Staging a larger tile invalidates the static seed this draw was queued to use.
								EnsureSlotTile(i, e.pendingScale);
								e.awaitingTileResult = false;
							}
							continue;
						}
					}
					// A redraw with no casters would clear the tile and mark it valid,
					// degenerating a good shadow to flat black -- keep prior content instead.
					emptyRender = e.Light->geomList.empty();
					AtlasTileTexels held{};
					keepPriorContent = emptyRender &&
					                   GetSlotTileTexels(i, held) && held.contentValid;
					if (!keepPriorContent)
						ClearSlotTile(i);
				}
				s_budget.BeginLight(e.Light, 1);
				bool rendered = true;
				s_cpuSubmitUs.fetch_add(TimeUs([&] { rendered = RenderLightGuarded(e.Light, tmp); }), std::memory_order_relaxed);
				s_cpuSubmitN.fetch_add(1, std::memory_order_relaxed);
				s_budget.EndLight(e.Light, 1);
				if (!rendered && !keepPriorContent)
					InvalidateSlotTileContent(i);
				// Commit the content scale only after the raster actually ran: a skipped
				// render must keep advertising the slot's held scale, or shaders sample
				// tile UVs against full-slice content until the geometry hash changes.
				if (rendered && !keepPriorContent) {
					e.renderedScale = e.pendingScale;
					// Never mark an EMPTY render valid: a starved fresh tile stays
					// contentValid=false, so the sample side reads UNSHADOWED, never a
					// degenerate (cleared) tile, even under high pressure.
					if (!emptyRender)
						MarkSlotTileRendered(i, true, *globals::game::frameCounter);
				}
			}
		}

		ServiceShadowFrameRecord();
		s_budget.EndRenderBatch();

		if (globals::game::isVR)
			*globals::game::drawStereo = savedStereo;
	}
}
