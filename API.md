# Open Shaders SKSE API

This document explains how another SKSE plugin can talk to Open Shaders (plugin name
`CommunityShaders`) at runtime. Revisions 1 through 4 share CSX's virtual-method
layout; revision 4 adds target-specific upscaling preflight. Open Shaders extends
that layout with wind sampling in revision 5. Earlier Open Shaders revision-4 wind
consumers must be rebuilt; see [Wind consumer migration](#wind-consumer-migration).

## Handshake Details

- Target plugin name: `CommunityShaders`
- Message type: `0x43534150` (`"CSAP"`, `CSMessage::kMessage_GetInterface`)
- Supported revisions: `1`, `2`, `3`, `4`, `5` (and `0` for "latest")
- Build number: `getBuildNumber()` returns `9`

To acquire the API interface:

1. Register your plugin's SKSE messaging listener.
2. On `SKSE::MessagingInterface::kPostLoad` (or later), dispatch a `CSMessage` to
   `"CommunityShaders"` with type `0x43534150`.
3. Read back `CSMessage::GetApiFunction` and invoke it with the desired revision.
4. Null-check the result; a null pointer means the plugin is missing, too old, or the
   revision is unknown.

The bundled convenience helper does all of this:

- `include/VRAPI/CSinterface001.h` (the interface contract; the only file consumers need)
- `src/VRAPI/CSinterface001.cpp` (optional `GetCSInterface001()` fetch-and-cache helper)

The helper requests its compiled header's full revision, currently 5. Consumers
needing only the shared upscaling methods should request revision 4 directly and
never call wind methods through that interface.

Wind consumers must request `CSInterfaceRevision005` explicitly and use their
weather fallback if it is unavailable. Neither revision `0` nor revision `4`
establishes wind capability across providers. API revision describes the binary
layout; build number `9` remains unchanged and does not advertise CSX's later
render-transition behavior.

### Consumer licensing

`CSinterface001.h` and `CSinterface001.cpp` are licensed under
LGPL-3.0-or-later (see `COPYING.LESSER`). All other files remain under
the project's default license. Consult the license text for the terms
that apply to your use.

## Threading Model

Getters and wind sampling are safe from any thread. Setters may also be called from any thread: the value is
staged atomically and applied on the render thread at the start of the next frame, exactly
as if it had been edited in the in-game menu. A getter called immediately after its setter
may still return the previous value until that frame boundary passes.

The revision-4 preflight reads a snapshot published by the render thread; it does
not enqueue settings or touch renderer state on the caller's thread. It returns
`kBlocked` until two consecutive frame snapshots agree. Pending upscaling API
patches invalidate the snapshot through their apply frame; fresh matching frame
snapshots are required before preflight resumes.

Preflight is advisory: menu changes and direct UI edits after publication can
make its result stale until the next snapshot. It does not reserve a transition
or add admission checks to the existing setters. A matching snapshot describes
configuration and render-scale allocation, not successful vendor evaluation.

## Method Reference

### Global Features

- `unsigned int getBuildNumber()`: Returns the build compatibility level (`9`).
- `bool GetSSSEnabled()` / `void SetSSSEnabled(bool enabled)`: Screen Space Shadows
  (`SSS` means Screen Space Shadows, not Subsurface Scattering). Takes effect live.
- `bool GetSSGIEnabled()` / `void SetSSGIEnabled(bool enabled)`: Screen Space Global
  Illumination. Takes effect live. Unlike the in-game checkbox, toggling through the
  API triggers an SSGI shader recompile.
- `bool GetVolumetricLightingExteriorEnabled()` / `void SetVolumetricLightingExteriorEnabled(bool enabled)`:
  Exterior volumetric lighting (god rays). Live on SE/AE; on VR the value is saved but
  only applies after a game restart (VR pre-allocates VL render targets at boot).
- `bool GetLightLimitFixContactShadowsEnabled()` / `void SetLightLimitFixContactShadowsEnabled(bool enabled)`:
  Light Limit Fix contact shadows. Takes effect live.

### Upscaler Configuration

- `UpscalePreset GetUpscalePreset()` / `void SetUpscalePreset(UpscalePreset preset)`:
  Shared DLSS/FSR render-scale preset. Supported values: `kNativeAA`, `kQuality`,
  `kBalanced`, `kPerformance`, `kUltraPerformance`. `kHoshipa` and `kUltraQuality`
  exist in the ABI but have no matching quality mode in this build; setting them logs
  a warning and is ignored. While render-at-upscaled-resolution is engaged the change
  is restart-gated; the getter reports the preset actually rendering.
- `DLSSProfile GetDLSSProfile()` / `void SetDLSSProfile(DLSSProfile profile)`:
  DLSS model preset (DLSS only; does not affect FSR). Supported: `kJ`, `kK`, `kL`,
  `kM`. `kF` is not available in this build's DLSS integration; setting it logs a
  warning and is ignored. Takes effect live. When the in-menu preset is `Default`
  (automatic selection), the legacy getter reports `kJ` because the ABI has no Auto
  value; this does not identify NVIDIA's selected preset. The revision-4 preflight
  treats an explicit DLSS profile request from Auto as a change.
- `UpscaleMethod GetUpscaleMethod()` / `void SetUpscaleMethod(UpscaleMethod method)`:
  Upscaler backend (`kNone`, `kTAA`, `kFSR`, `kDLSS`). On systems without DLSS,
  `kDLSS` coerces to `kFSR`. Restart-gated while render-at-upscaled-resolution is
  engaged; the getter reports the active method.
- `bool GetRenderAtUpscaleResEnabled()` / `void SetRenderAtUpscaleResEnabled(bool enabled)`:
  The VR render-at-upscaled-resolution (Render Scale Mode) request. The setting is
  restart-gated: it is saved immediately but engages/disengages at the next game start.
- `bool GetRenderAtUpscaleResActive()`: Whether the render-scale hook is actually
  active in the current session (as opposed to merely requested).

### ABI-Compatible Render-Scale Methods

This build has no live render-scale transition staging: restart-gated settings apply at
the next game start rather than through a runtime relatch. The following entry points are
kept for ABI compatibility and are safe to call with any argument:

- `void SetVRUpscalingTransitionProfile(bool renderScaleModeEnabled, UpscalePreset preset, DLSSProfile profile)`:
  No transition is staged. If all arguments are supported values, the corresponding
  settings are written together (restart-gated ones apply at next boot); otherwise the
  whole call is ignored with a warning.
- `void SetVRUpscalingTransitionProfileForMethod(UpscaleMethod method, bool renderScaleModeEnabled, UpscalePreset preset, DLSSProfile profile)`:
  Same semantics, with the explicit method included.
- `uint32_t GetVRUpscalingApplyBlockReasons()`: Always returns `0` (never blocked).
- `bool IsVRUpscalingProfileApplyAllowed()`: Always returns `true`.
- `VRUpscalingTransitionProfileDecision GetVRUpscalingTransitionProfileDecision(UpscaleMethod method, bool renderScaleModeEnabled, UpscalePreset preset, DLSSProfile profile)`
  (revision 4): Evaluates this exact target against the last stable VR frame
  snapshot. The result is `kBlocked = 0`, `kNoChange = 1`, or `kApply = 2`.

For `kBlocked`, retain the desired target and retry later. Some targets require a
restart and remain blocked for the session. For `kNoChange`, the supported target
and physical render-scale state matched in that snapshot; do not call the setter. For
`kApply`, immediately call `SetVRUpscalingTransitionProfileForMethod` with the
same arguments. The setter uses the existing frame-staging path; preflight does
not reserve a transition or make the later setter synchronous.

Preflight conservatively blocks unsupported enum values, unavailable DLSS,
non-VR sessions, loading/main/RaceSex menus, paused menus, OpenComposite ownership,
explicit custom scale, display-size drift, incomplete PerfMode post resources,
and unsettled upscaling API changes.
It also rejects DLSS profiles incompatible with the configured foveation mode,
including J/K in Faster mode when switching from FSR to DLSS.
It also blocks runtime changes to Render Scale Mode and changes to method or
quality while that mode is active, since those require a restart in this build.
With Render Scale Mode off, supported live method, quality, and DLSS profile
changes can return `kApply`; a DLSS profile change can also apply while the same
Render Scale Mode method and quality remain active. This does not add CSX's
loading-handoff admission, renderer relatch machinery, or fade ownership.

The advisory `CSVRRenderScaleTransitionFade*` constants in the header are retained for
source compatibility only; they have no meaning here.

### Wind Sampling (revision 5)

- `bool SampleWind(const WindVector* positions, WindSample* samples, uint32_t count)`:
  Samples multiple world positions from one immutable wind simulation snapshot. The
  call returns `false` until the first snapshot is available or when its arguments are
  invalid. `baseVelocity` is the weather-driven wind before procedural gusts;
  `gustVelocity` is the local procedural delta; `transientVelocity` contains impacts,
  shouts, wingbeats, and other transient forces; `finalVelocity` is their sum.
  `ambientGust` and `transientIntensity` expose normalized response values, and
  `frameId` identifies the shared snapshot used for the whole batch. Positions use
  Skyrim world-space units. Velocity vectors encode wind direction and Open Shaders'
  normalized response magnitude; they are not calibrated world units per second.

    Batch related objects in one call. Open Shaders briefly locks once to copy the
    published snapshot, then releases the lock before evaluating the positions. A
    single batch avoids lock and ABI overhead for every object. The maximum batch size
    is `CSWindMaximumBatchSize` positions.

- `SampleWindExcludingHavokImpulses` (revision 5): Returns `wind`, the full visual sample,
  and `windExcludingHavokImpulses` from the same frame. The latter is base wind plus local
  gusts plus only transients **not** marked as native physics. The velocity
  vectors encode normalized wind responses, not measured object velocities
  or forces.

    "Native physics" describes a transient whose triggering game event already
    applies its own force to Skyrim Havok objects. Open Shaders keeps that
    transient in `wind.transientVelocity` and `wind.finalVelocity` for grass,
    trees, and other visuals, but omits its wind proxy from `windExcludingHavokImpulses` so
    a Havok consumer does not apply a second push for the same event. This is a
    source-level tag, not a query of whether a particular object was hit.
    Consumers whose objects do not receive the native impulse can use the full
    `wind.finalVelocity` instead.

    The built-in routers mark Unrelenting Force, impacts with positive force in
    their projectile or explosion records, and VR thrown-weapon impacts as
    native. Other sources remain eligible for external physics pushes. The
    sampler does not automatically discover every Havok event. Both sampling
    methods require revision 5.

### Wind consumer migration

Earlier Open Shaders revision-4 binaries placed `SampleWind` and
`SampleWindExcludingHavokImpulses` at virtual slots 22 and 23 (counting from zero).
The shared layout puts revision-4 preflight at slot 22 and revision-5 wind at
slots 23 and 24. A provider cannot distinguish the two old revision-4 layouts
from an untagged `GetApi(4)` request.

Rebuild wind consumers with the current header and request revision 5 exactly.
Do not fall back to wind through revision 4. An old consumer's excluded-wind call
can dispatch the ordinary sampler successfully, writing 64-byte samples where
the consumer expects an 80-byte stride. Null checks and exception guards cannot
detect that silent mismatch. Coordinate the consumer update with the provider
release; a version-string exclusion for CSX alone does not protect an old wind
consumer from the corrected Open Shaders layout.

## Compatibility Guidance

- Always null-check the API pointer and treat a missing API as optional integration.
- Preserve the shared revision-1 through revision-4 slots and append future
  virtual methods after the revision-5 wind entries.
- Settings changed through this API are persisted with Open Shaders' own settings when
  the user saves them in the menu; the API does not force a save itself.
- Setters targeting a feature the user disabled at boot are ignored (and logged); the
  corresponding getter continues to report the stored value.
