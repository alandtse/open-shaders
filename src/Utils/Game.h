// functions that get or set game data

#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

#include "Globals.h"
#include "Utils/GameConstants.h"
#include "Utils/ScreenRect.h"

/**
 @def GET_INSTANCE_MEMBER
 @brief Set variable in current namespace based on instance member from GetRuntimeData or GetVRRuntimeData.

 @warning The class must have both a GetRuntimeData() and GetVRRuntimeData() function.

 @param a_value The instance member value to access (e.g., renderTargets).
 @param a_source The instance of the class (e.g., state).
 @result The a_value will be set as a variable in the current namespace. (e.g., auto& renderTargets = state->renderTargets;)
 */
#define GET_INSTANCE_MEMBER(a_value, a_source)                                     \
	/* Keep raw runtime check: this macro can be used before globals::ReInit(). */ \
	auto& a_value = !REL::Module::IsVR() ? a_source->GetRuntimeData().a_value : a_source->GetVRRuntimeData().a_value;

/**
 @def GET_INSTANCE_MEMBER_PTR
 @brief Return refptr to runtimedata in current namespace based on instance member from GetRuntimeData or GetVRRuntimeData.

 @warning The class must have both a GetRuntimeData() and GetVRRuntimeData() function.

 @param a_value The instance member value to access (e.g., renderTargets).
 @param a_source The instance of the class (e.g., state).
 @result The a_value will be returned as a refptr. (e.g., &state->renderTargets;)
 */
#define GET_INSTANCE_MEMBER_PTR(a_value, a_source)                                 \
	/* Keep raw runtime check: this macro can be used before globals::ReInit(). */ \
	&(!REL::Module::IsVR() ? a_source->GetRuntimeData().a_value : a_source->GetVRRuntimeData().a_value)

/**
 @def GET_INSTANCE_MEMBER_VRPTR
 @brief Like GET_INSTANCE_MEMBER, for classes whose GetVRRuntimeData() returns
 a pointer instead of a reference (e.g. ImageSpaceManager).

 @warning The class must have GetRuntimeData() (reference) and GetVRRuntimeData() (pointer).

 @param a_value The instance member value to access (e.g., BSImagespaceShaderApplyReflections).
 @param a_source The instance of the class (e.g., imageSpaceManager).
 @result The a_value will be set as a variable in the current namespace.
 */
#define GET_INSTANCE_MEMBER_VRPTR(a_value, a_source)                               \
	/* Keep raw runtime check: this macro can be used before globals::ReInit(). */ \
	auto& a_value = !REL::Module::IsVR() ? a_source->GetRuntimeData().a_value : a_source->GetVRRuntimeData()->a_value;

/**
 @def CALL_WITH_RUNTIME_DATA
 @brief Invoke a_fn with a_source's VR-or-flat RuntimeData, picking by IsVR(). Use when
 GetRuntimeData()/GetVRRuntimeData() return differently-laid-out struct types (so a single
 ternary can't unify them) but the same logic still applies to either -- a_fn must be a
 generic callable (e.g. a lambda taking `auto&`).

 @warning The class must have both a GetRuntimeData() and GetVRRuntimeData() function.

 @param a_source The instance of the class (e.g., shadowState).
 @param a_fn A generic callable invoked with the resolved runtime data.
 */
#define CALL_WITH_RUNTIME_DATA(a_source, a_fn)                                                \
	/* do/while(0): makes this act like one statement, safe inside a caller's own if/else. */ \
	do {                                                                                      \
		/* Keep raw runtime check: this macro can be used before globals::ReInit(). */        \
		if (!REL::Module::IsVR())                                                             \
			(a_fn)((a_source)->GetRuntimeData());                                             \
		else                                                                                  \
			(a_fn)((a_source)->GetVRRuntimeData());                                           \
	} while (0)

namespace Util::EnvironmentControls
{
	inline constexpr float kDefaultTimeScale = 20.0f;
	inline constexpr float kHoursPerDay = 24.0f;

	/// Select a weather, retargeting an existing lock and ending any temporary preview.
	void ChangeWeather(RE::TESWeather* weather, bool instant);
	/// Release locks and return to the engine's default weather.
	void ResetWeather();
	/// Refresh an edited current weather without releasing an active lock.
	void RefreshWeather(RE::TESWeather* weather);
	/// Hold the dominant weather during a slider interaction, ending any temporary preview.
	void BeginGameHourScrub();
	/// Release the slider's temporary weather lock, preserving any earlier explicit lock.
	void EndGameHourScrub();
	/// Set the hour and end any preview; optionally defer sky synchronization while scrubbing.
	bool SetGameHour(float hour, bool synchronize = true);
	/// Update the running or saved timescale and end any temporary preview.
	void SetTimeScale(float timeScale);

	/// Report successful installation of the existing engine weather guards.
	void SetWeatherLockAvailable();
	/// Return whether engine weather changes can be guarded.
	bool IsWeatherLockAvailable();
	/// Return the weather held by either editor, or nullptr.
	RE::TESWeather* GetLockedWeather();
	/// Replace a preview with an explicit weather lock; nullptr releases the lock.
	void SetLockedWeather(RE::TESWeather* weather);
	/// Maintain shared weather and preview-time locks once per frame.
	void MaintainLocks();
	/// Pause game time, ending any temporary preview first.
	void PauseTime();
	/// Restore game-time progression, ending any temporary preview first.
	void ResumeTime();
	/// Return whether the shared time control is paused.
	bool IsTimePaused();
	/** @brief True while the time pause belongs to a preview and ends with it. */
	bool IsTimePausedByPreview();
	/// Return the timescale to restore when resuming.
	float GetSavedTimeScale();
	/// Give the game its own timescale back while it saves; ReturnPauseAfterSave() pauses it again.
	void ReleaseTimeForSave();
	/// Called once a frame, also with shader effects off; returns the pause once the save is over.
	void ReturnPauseAfterSave();
	/// Reset the running or saved timescale to its default.
	void ResetTimeScale();
	/// Keep time running across loading, sleep/wait and fast-travel menus.
	void SetTimeRunningForMenu(bool needsRunningTime);
	/// Start or retarget a weather/time lock; time-only previews hold current weather and Stop restores prior controls.
	bool StartPreview(RE::TESWeather* weather, std::optional<float> hour);
	/// Release the preview and restore the controls that preceded it, not the old game hour.
	void StopPreview();
	/// Return whether a temporary weather or time lock is active.
	bool IsPreviewActive();
}

namespace Util::SceneTravel
{
	/** @brief Cache location-to-cell fallbacks after plugin records finish loading. */
	void CacheLocationDestinations();
	/** @brief Resolve a cell, worldspace or location to its validated console travel command. */
	std::optional<std::string> GetCommand(RE::TESForm* destination, std::string_view cellEditorId = {});
	/** @brief Queue travel on the game thread; return false if the destination is unavailable. */
	bool Go(RE::TESForm* destination, std::string_view cellEditorId = {});
}

namespace Util
{
	inline constexpr float kFallbackCameraAspect = 16.0f / 9.0f;

	/// Eyes packed side by side in per-frame render targets: 2 in VR, 1 flat.
	inline uint32_t EyeCount() { return globals::game::isVR ? 2u : 1u; }

	/// Byte stride of one vertex, decoded from a packed BSGraphics vertex descriptor.
	constexpr uint32_t VertexStrideFromDesc(uint64_t vertexDesc) { return static_cast<uint32_t>((4 * vertexDesc) & 0x3C); }

	/// Byte width of the position attribute, which ends where the first other attribute starts; 0 when it is not 8 or 16.
	inline uint32_t VertexPositionBytes(const RE::BSGraphics::VertexDesc& a_desc, uint32_t a_stride)
	{
		static constexpr std::pair<RE::BSGraphics::Vertex::Flags, RE::BSGraphics::Vertex::Attribute> attributes[]{
			{ RE::BSGraphics::Vertex::VF_UV, RE::BSGraphics::Vertex::VA_TEXCOORD0 },
			{ RE::BSGraphics::Vertex::VF_UV_2, RE::BSGraphics::Vertex::VA_TEXCOORD1 },
			{ RE::BSGraphics::Vertex::VF_NORMAL, RE::BSGraphics::Vertex::VA_NORMAL },
			{ RE::BSGraphics::Vertex::VF_TANGENT, RE::BSGraphics::Vertex::VA_BINORMAL },
			{ RE::BSGraphics::Vertex::VF_COLORS, RE::BSGraphics::Vertex::VA_COLOR },
			{ RE::BSGraphics::Vertex::VF_SKINNED, RE::BSGraphics::Vertex::VA_SKINNING },
			{ RE::BSGraphics::Vertex::VF_LANDDATA, RE::BSGraphics::Vertex::VA_LANDDATA },
			{ RE::BSGraphics::Vertex::VF_EYEDATA, RE::BSGraphics::Vertex::VA_EYEDATA }
		};
		uint32_t bytes = a_stride;
		for (const auto& [flag, attribute] : attributes) {
			if (a_desc.HasFlag(flag)) {
				const auto offset = a_desc.GetAttributeOffset(attribute);
				if (offset > 0 && offset < bytes)
					bytes = offset;
			}
		}
		return a_stride != 0 && (bytes == 8 || bytes == 16) ? bytes : 0;
	}

	/// BSX flags marking geometry that moves or changes, so it cannot be captured as static.
	inline constexpr int32_t kDynamicGeometryBSXFlags =
		static_cast<int32_t>(RE::BSXFlags::Flag::kRagdoll) |
		static_cast<int32_t>(RE::BSXFlags::Flag::kDynamic) |
		static_cast<int32_t>(RE::BSXFlags::Flag::kAddon) |
		static_cast<int32_t>(RE::BSXFlags::Flag::kNeedsTransformUpdate) |
		static_cast<int32_t>(RE::BSXFlags::Flag::kMagicShaderParticles) |
		static_cast<int32_t>(RE::BSXFlags::Flag::kLights) |
		static_cast<int32_t>(RE::BSXFlags::Flag::kBreakable) |
		static_cast<int32_t>(RE::BSXFlags::Flag::kSearchedBreakable);

	/// Width of one eye in a packed target that is `fullWidth` wide.
	template <class T>
	inline T EyeWidth(T fullWidth)
	{
		return fullWidth / static_cast<T>(EyeCount());
	}

	/**
	 * @brief Address of the per-frame call inside the engine's main update that main-thread hooks wrap.
	 *        Several features chain a thunk here, so the address is resolved in one place.
	 */
	[[nodiscard]] std::uintptr_t MainUpdateCallSite();

	/** @brief Forces weather and refreshes its cloud passes and sky model. */
	void ForceWeather(RE::Sky* a_sky, RE::TESWeather* a_weather, bool a_override);
	/** @brief Holds settled weather without resetting the sky, forcing only a different or transitioning weather. */
	void ReapplyWeatherLock(RE::Sky* a_sky, RE::TESWeather* a_weather);

	/** @brief Pending celestial synchronization requests consumed by the sky update hook. */
	struct CelestialTransitionRequest
	{
		bool timeJump = false;
		bool gameLoad = false;
	};

	/** @brief Sets whether a sky update hook can synchronize celestial transitions. */
	void SetCelestialTransitionHandlerAvailable(bool a_available);
	/** @brief Requests celestial synchronization after an abrupt game-time change. */
	void RequestTimeJumpTransition();
	/** @brief Requests celestial synchronization after loading an existing save. */
	void RequestGameLoadTransition();
	/** @brief Consumes pending celestial synchronization requests. */
	[[nodiscard]] CelestialTransitionRequest ConsumeCelestialTransitionRequest();
	/** @brief Marks a celestial transition ready for dependent rendering updates. */
	void CompleteCelestialTransition();
	/** @brief Returns the latest completed celestial-transition generation. */
	[[nodiscard]] std::uint32_t GetCompletedCelestialTransitionGeneration();

	void StoreTransform3x4NoScale(DirectX::XMFLOAT3X4& Dest, const RE::NiTransform& Source);

	/** @brief Samples cell water relative to the supplied eye position or the active view. */
	float4 TryGetWaterData(float offsetX, float offsetY, const RE::NiPoint3* a_eyePosition = nullptr);
	float4 GetCameraData();
	bool GetTemporal();
	// Toggle the ISTemporalAA scene-resolve flag (companion to GetTemporal).
	void SetTemporal(bool enabled);
	// Disable vanilla TAA (bUseTAA:Display). CS drives TAA itself.
	void DisableVanillaTAA();
	float GetVerticalFOVRad();
	/** @brief Returns the visible sun disc's opacity, or zero when hidden. */
	float GetSunVisibility();
	/** @brief Returns the sun's normalized world direction from its current local position. */
	RE::NiPoint3 GetSunDirection();
	/** @brief Returns a moon's normalized world direction, including celestial synchronization. */
	RE::NiPoint3 GetMoonDirection(const RE::Moon* moon);

	/** @brief Requests the optional True Directional Movement target API. */
	void RequestTargetLockAPI();
	/** @brief Returns the current TDM target handle, or an empty handle when unavailable. */
	RE::ActorHandle GetTargetLockTarget();
	/** @brief Returns the dialogue speaker handle, falling back to the last speaker. */
	RE::ObjectRefHandle GetDialogueTarget();
	/** @brief Returns the reference currently selected in the console. */
	RE::NiPointer<RE::TESObjectREFR> GetSelectedConsoleReference();
	/** @brief Returns the per-eye viewport aspect ratio, falling back to 16:9 before initialization. */
	float GetCameraAspectRatio();
	/** @brief Returns the flat camera's world FOV in degrees, or null when unavailable or in VR. */
	float* GetWorldFOV();
	/** @brief Gets the camera position using runtime-specific camera states. */
	RE::NiPoint3 GetCameraPosition();
	/** @brief Returns the head or reference position of a non-null reference. */
	RE::NiPoint3 GetReferenceFocusPosition(RE::TESObjectREFR* a_ref);
	/** @brief Returns camera-to-reference focus distance in game units. */
	float GetCameraDistanceToReference(RE::TESObjectREFR* a_ref);
	/** @brief Projects a flat-runtime reference into top-left depth texture coordinates. */
	bool GetReferenceFocusCoord(RE::TESObjectREFR* a_ref, float2& a_focusCoord);
	/** @brief Projects a flat-runtime world position into top-left normalized screen coordinates. */
	bool GetWorldFocusCoord(const RE::NiPoint3& position, float2& a_focusCoord);

	RE::NiPoint3 GetAverageEyePosition();
	RE::NiPoint3 GetEyePosition(int eyeIndex);
	RE::BSGraphics::ViewData GetCameraData(int eyeIndex);
	/** @brief The world camera's camera-table entry: the jittered one the scene draws with, else the unjittered one; null if neither exists. */
	RE::BSGraphics::CameraStateData* FindWorldCameraEntry();

	/** @brief Whether the engine is accumulating the first-person view. */
	bool IsFirstPersonPass();
	/** @brief Whether the active accumulator is drawing a shadow map. */
	bool IsShadowMapPass();

	/** @brief Whether the address lies in the game executable's image, as the vtable pointer of a live game object does. */
	bool InGameImage(std::uintptr_t address);

	enum class PassCheck : uint8_t
	{
		Shader,
		AttachedGeometry
	};

	/** @brief Last-resort validation of a shader or of a pass requiring the geometry's own property. */
	bool IsRenderPassFreed(const RE::BSRenderPass* pass, PassCheck check) noexcept;
	/** @brief Distance from the first eye to the near side of the geometry's bound; 0 in the first-person view. */
	float GetPassDistance(const RE::BSGeometry& a_geometry);

	float2 ConvertToDynamic(float2 a_size, bool a_ignoreLock = false);

	// Game unit conversions
	namespace Units
	{
		// Conversion constants
		constexpr float GAME_UNIT_TO_CM = 1.428f;
		constexpr float GAME_UNIT_TO_M = GAME_UNIT_TO_CM / 100.0f;
		constexpr float GAME_UNIT_TO_KM = GAME_UNIT_TO_M / 1000.0f;
		constexpr float GAME_UNIT_TO_FEET = GAME_UNIT_TO_CM / 30.48f;
		constexpr float GAME_UNIT_TO_INCHES = GAME_UNIT_TO_CM / 2.54f;
		/** @brief Game units in one metre, for physical constants converted into the engine's scale. */
		constexpr float METERS_TO_GAME_UNIT = 1.0f / GAME_UNIT_TO_M;

		// Wind speed conversions
		constexpr float WIND_RAW_TO_NORMALIZED = 1.0f / 255.0f;  // Raw to 0-1 scale
		constexpr float WIND_RAW_TO_PERCENT = 100.0f / 255.0f;   // Raw to percentage

		// Direction conversions
		constexpr float DIR_RAW_TO_DEGREES = 360.0f / 256.0f;    // Raw 0-256 to 0-360 degrees
		constexpr float DIR_RANGE_TO_DEGREES = 180.0f / 256.0f;  // Range 0-256 to 0-180 degrees
		constexpr float RADIANS_TO_DEGREES = 180.0f / DirectX::XM_PI;

		// Distance conversions
		inline float GameUnitsToMeters(float gameUnits) { return gameUnits * GAME_UNIT_TO_M; }
		inline float GameUnitsToCm(float gameUnits) { return gameUnits * GAME_UNIT_TO_CM; }
		inline float GameUnitsToKm(float gameUnits) { return gameUnits * GAME_UNIT_TO_KM; }
		inline float GameUnitsToFeet(float gameUnits) { return gameUnits * GAME_UNIT_TO_FEET; }
		inline float GameUnitsToInches(float gameUnits) { return gameUnits * GAME_UNIT_TO_INCHES; }

		// Wind speed conversions
		inline float WindRawToNormalized(uint8_t rawWind) { return rawWind * WIND_RAW_TO_NORMALIZED; }
		inline float WindRawToPercent(uint8_t rawWind) { return rawWind * WIND_RAW_TO_PERCENT; }

		// Direction conversions
		inline float DirectionRawToDegrees(uint8_t rawDirection) { return rawDirection * DIR_RAW_TO_DEGREES; }
		inline float DirectionRangeToDegrees(uint8_t rawRange) { return rawRange * DIR_RANGE_TO_DEGREES; }
		inline float RadiansToDegrees(float radians) { return radians * RADIANS_TO_DEGREES; }

		// Angle normalization helpers
		inline float NormalizeDegrees0To360(float degrees)
		{
			if (!std::isfinite(degrees))
				return 0.0f;
			degrees = std::fmod(degrees, 360.0f);
			if (degrees < 0.0f)
				degrees += 360.0f;
			// A tiny negative value plus 360.0f rounds to exactly 360.0f.
			if (degrees >= 360.0f)
				degrees -= 360.0f;
			return degrees;
		}

		inline float NormalizeDegreesToSignedRange(float degrees)
		{
			if (!std::isfinite(degrees))
				return 0.0f;
			degrees = std::fmod(degrees, 360.0f);
			if (degrees > 180.0f)
				degrees -= 360.0f;
			if (degrees < -180.0f)
				degrees += 360.0f;
			return degrees;
		}

		// Formatted string helpers for tooltips
		inline std::string FormatDistance(float gameUnits)
		{
			return std::format("{:.1f} units ({:.2f} m, {:.1f} ft)",
				gameUnits, GameUnitsToMeters(gameUnits), GameUnitsToFeet(gameUnits));
		}
		inline std::string FormatWindSpeed(uint8_t rawWind)
		{
			return std::format("{:.1f}% (raw {}, {:.2f} normalized)",
				WindRawToPercent(rawWind), rawWind, WindRawToNormalized(rawWind));
		}

		inline std::string FormatDirection(uint8_t rawDirection)
		{
			return std::format("{:.1f}° (raw {})",
				DirectionRawToDegrees(rawDirection), rawDirection);
		}
	}

	struct DispatchCount
	{
		uint x;
		uint y;
	};
	DispatchCount GetScreenDispatchCount(bool a_dynamic = true);

	/**
	 * @brief Projects a world-space box to the pixel rectangle it covers, widened by one pixel.
	 * @param a_center Box center in world space.
	 * @param a_halfExtent Box half extents in world space.
	 * @param a_size Target size in pixels; a fractional size is clamped to its ceiling. On VR, the size of one eye.
	 * @param a_eyeIndex Eye whose camera projects the box; the rectangle is relative to that eye's own view.
	 * @return The clamped rectangle, empty when the box is outside the view, or the whole target when it crosses the eye plane.
	 */
	ScreenRect ProjectBoxToScreenRect(const float3& a_center, const float3& a_halfExtent, float2 a_size, uint32_t a_eyeIndex = 0);

	/**
	 * @brief Checks if dynamic resolution is currently enabled.
	 *
	 * @return true if dynamic resolution is enabled, false otherwise.
	 */
	bool IsDynamicResolution();

	/**
	 * Usage:
	 * static FrameChecker frame_checker;
	 * if(frame_checker.isNewFrame())
	 *     ...
	*/
	class FrameChecker
	{
	private:
		uint32_t last_frame = UINT32_MAX;

	public:
		bool IsNewFrame(uint32_t frame)
		{
			bool retval = last_frame != frame;
			last_frame = frame;
			return retval;
		}
		bool IsNewFrame();
	};

	/**
	 * @brief Limits a graph to one sample per frame. Graphs only sample while drawn, so
	 * after a skipped frame the next samples carry the hidden gap and the open hitch;
	 * the first kWarmupFrames are dropped so they don't dominate the graph's scale.
	 */
	class GraphSampleGate
	{
	private:
		uint32_t lastFrame = UINT32_MAX;
		uint32_t warmupFrames = 0;

	public:
		// Covers the open hitch plus the profiler's 3-frame readback latency.
		static constexpr uint32_t kWarmupFrames = 10;

		/**
		 * @brief Whether the graph should record a sample this frame.
		 * @param frame Current frame number.
		 * @return False for repeat calls within a frame and while warming up after a skipped frame.
		 */
		bool ShouldSample(uint32_t frame)
		{
			if (frame == lastFrame)
				return false;
			if (frame != lastFrame + 1)
				warmupFrames = kWarmupFrames;
			lastFrame = frame;
			if (warmupFrames == 0)
				return true;
			warmupFrames--;
			return false;
		}

		/** @brief ShouldSample() for the current render frame. */
		bool ShouldSample();
	};

	/**
     * @brief Retrieves the seasonal texture swap for a given texture set, if available.
     *
     * This function checks if a given texture set has been swapped by Seasons of Skyrim.
     * If swapped, pad12C will be > 0 and will be the formid of the swapped texture set.
     *
     * @param textureSet Pointer to the original BGSTextureSet to check for seasonal swaps.
     *                   Can be nullptr.
     *
     * @return Pointer to the seasonal swap texture set if found and valid, otherwise
     *         returns the original textureSet parameter. Returns nullptr if the input
     *         textureSet is nullptr.
     */
	[[nodiscard]] RE::BGSTextureSet* GetSeasonalSwap(RE::BGSTextureSet* textureSet);

	/** @brief Whether Seasons of Skyrim (po3_SeasonsOfSkyrim.dll) is loaded. */
	[[nodiscard]] inline bool IsSeasonsOfSkyrimLoaded()
	{
		static const bool loaded = GetModuleHandle(L"po3_SeasonsOfSkyrim.dll") != nullptr;
		return loaded;
	}

	/**
	 * @brief GetSeasonalSwap for land that may never have loaded. Seasons of Skyrim writes pad12C only when the engine
	 * sets up a loaded cell's land, so this asks it for the swap in the current season and worldspace instead.
	 */
	[[nodiscard]] RE::BGSTextureSet* ResolveSeasonalSwap(RE::BGSTextureSet* textureSet);

	// TESForm formatting helpers
	std::string FormatTESForm(const RE::TESForm* form);
	std::string FormatWeather(const RE::TESWeather* weather);

	/** @brief Tangent of a sky billboard angular half-width, or the fallback when its bound is unavailable. */
	float GetBillboardHalfTan(const RE::NiAVObject* a_billboard, const RE::NiPoint3& a_viewer, float a_fallback);

	/** @brief Borrow the first scene owner (or first actor owner) in a bounded, AV-guarded parent walk; readSucceeded distinguishes faults. */
	[[nodiscard]] RE::TESObjectREFR* FindSceneOwner(const RE::NiAVObject* object, bool actorOnly = false, bool* readSucceeded = nullptr) noexcept;

	/** @brief Borrow the player's actual parent cell on the game thread, or nullptr. */
	[[nodiscard]] const RE::TESObjectCELL* GetPlayerCell();

	/** @brief Game-thread snapshot of the player's spatial location. Form pointers are borrowed. */
	struct PlayerSpatialLocation
	{
		const RE::TESObjectCELL* cell;
		const RE::TESWorldSpace* worldspace;  ///< Null for interiors or an unavailable exterior worldspace.
		RE::NiPoint3 position;
	};
	[[nodiscard]] std::optional<PlayerSpatialLocation> GetPlayerSpatialLocation();

	bool IsInterior();
	/** @brief Returns the active interior cell or exterior worldspace's editor ID, or an empty view. */
	std::string_view GetCurrentWorldspaceOrCellEditorID();
	/** @brief Identifies object LOD tree geometry from its name and shader flags. */
	bool IsObjectLODTree(const char* name, const RE::BSShaderProperty* property);
	/** @brief Returns whether a reference is flora or a tree with a harvestable item. */
	bool IsHarvestableFlora(RE::TESObjectREFR* a_ref);
	/** @brief Returns the smallest sphere enclosing both bounds. */
	RE::NiBound MergeBounds(const RE::NiBound& a_lhs, const RE::NiBound& a_rhs);
	/** @brief Returns the calendar's zero-based month including the elapsed fraction of that month. */
	float GetFractionalGameMonth(const RE::Calendar& calendar);
	/** @brief One precipitation setting of a weather, or nullopt when the weather has no value at that index. */
	[[nodiscard]] std::optional<RE::BGSShaderParticleGeometryData::SETTING_VALUE> GetPrecipitationSetting(
		const RE::TESWeather* weather, RE::BGSShaderParticleGeometryData::DataID id);
	/** @brief Returns finite particle density times gravity velocity, or zero without precipitation data. */
	float GetPrecipitationIntensity(const RE::TESWeather* weather);
	/** @brief Share of the local weather chances that bring snow; none until the weather lists are known. */
	std::optional<float> GetSnowyWeatherShare(RE::TESObjectCELL* a_cell);
	/** @brief Identifies models under the architecture or dungeons asset directories. */
	bool IsArchitecturalModel(const RE::TESModel* model);
	/** @brief Returns whether a base form is a supported placed-fire candidate. */
	bool IsPlacedFireCandidate(RE::TESBoundObject* a_base);
	/** @brief Identifies additive fire geometry from effect material and particle data. */
	bool IsFireGeometry(RE::BSGeometry* a_geometry);
	/** @brief Finds fire geometry and appends visible positive-radius bounds, preserving ancestor culling. */
	void CollectFireGeometry(RE::NiAVObject* a_object, bool a_hidden, bool& a_hasFire, std::vector<RE::NiBound>& a_samples);

	/** @brief Sun disc visibility in [0, 1] from its sky shader blend alpha; 0 when the sun is missing or hidden. */
	float GetSunVisibility(const RE::Sun* a_sun);

	/**
	 * @brief Resolves the worldspace supplying LAND data through parent inheritance.
	 * @return The LAND owner, or nullptr for a null input.
	 */
	RE::TESWorldSpace* GetLandDataWorldspace(RE::TESWorldSpace* worldSpace);

	/** @brief Calls `visit` with every cell of the loaded exterior grid and its absolute cell coordinates. */
	void ForEachGridCell(const std::function<void(RE::TESObjectCELL& cell, int32_t x, int32_t y)>& visit);

	/** @brief Follows the parents a worldspace shares its climate with, so a walled city stands for Tamriel; null stays null. */
	RE::TESWorldSpace* GetSkyWorldspace(RE::TESWorldSpace* worldSpace);

	/**
	 * @brief Converts a 2D world position to cell coordinates.
	 *
	 * @param worldPos The world position as a 2D point.
	 * @param x Output parameter for the cell X coordinate.
	 * @param y Output parameter for the cell Y coordinate.
	 */
	void WorldToCell(const RE::NiPoint2& worldPos, int32_t& x, int32_t& y);

	/**
	 * @brief Converts a 3D world position to cell coordinates.
	 *
	 * @param worldPos The world position as a 3D point.
	 * @param x Output parameter for the cell X coordinate.
	 * @param y Output parameter for the cell Y coordinate.
	 */
	void WorldToCell(const RE::NiPoint3& worldPos, int32_t& x, int32_t& y);

	/** @brief The square block of exterior cells the engine currently keeps loaded around the player. */
	struct ExteriorGrid
	{
		int32_t originX;  ///< Cell X of the grid's first column.
		int32_t originY;  ///< Cell Y of the grid's first row.
		uint32_t width;   ///< Cells per side.
	};

	/** @brief The loaded exterior grid, or nullopt in an interior, without a worldspace, or before the grid exists. */
	[[nodiscard]] std::optional<ExteriorGrid> GetExteriorGrid();

	/**
	 * @brief Terrain of the attached cell at grid column x, row y, or nullptr when its land mesh is not loaded.
	 * @param a_grid A grid from GetExteriorGrid.
	 */
	[[nodiscard]] const RE::TESObjectLAND* GetLoadedLand(const ExteriorGrid& a_grid, uint32_t x, uint32_t y);

	/**
	 * @brief Derives inward-facing world-space frustum planes from a camera frustum and transform.
	 * @param edgePadding World units the four side planes are pushed outward.
	 */
	void ComputeFrustumPlanes(RE::NiFrustumPlanes& out, const RE::NiFrustum& viewFrustum, const RE::NiTransform& transform, float edgePadding = 0.0f);
	/** @brief The six frustum planes (inward normal, distance) of a view-projection whose positions are camera-relative. Exact per eye in VR. */
	void ComputeCameraRelativeFrustumPlanes(float (*out)[4], const Matrix& viewProj);

	/** @brief True when a sphere is not fully outside any of the frustum's planes. */
	[[nodiscard]] bool IsSphereInFrustum(const RE::NiFrustumPlanes& frustum, const RE::NiPoint3& center, float radius);

	/**
	 * @brief Converts a four-character string to a uint32_t for efficient comparison.
	 *
	 * Four Character Code (FCC) allows representing section names in plugin files
	 * as human-readable strings in code, while compiling to simple integer comparisons
	 * with no runtime cost compared to string comparisons.
	 *
	 * @param s A null-terminated array of exactly 4 characters.
	 * @return The four characters packed into a uint32_t (little-endian).
	 */
	constexpr uint32_t FCC(const char s[4]) noexcept
	{
		return s[0] | s[1] << 8 | s[2] << 16 | s[3] << 24;
	}
}  // namespace Util
