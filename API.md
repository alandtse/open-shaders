# Open Shaders SKSE API

This document explains how another SKSE plugin can talk to Open Shaders (plugin name
`CommunityShaders`) at runtime. CSAP revisions 1 to 4 use CSX's virtual-method
layout. Open Shaders-only features, such as wind, are not part of CSAP; see
[Wind](#wind).

## Handshake Details

- Target plugin name: `CommunityShaders`
- Message type: `0x43534150` (`"CSAP"`, `CSMessage::kMessage_GetInterface`)
- Supported revisions: `1`, `2`, `3`, `4` (and `0`, which means `4`)
- Build number: `getBuildNumber()` returns `9`

To acquire the API interface:

1. Register your plugin's SKSE messaging listener.
2. On `SKSE::MessagingInterface::kPostPostLoad` (or later), dispatch a `CSMessage` to
   `"CommunityShaders"` with type `0x43534150`.
3. Read back `CSMessage::GetApiFunction` and invoke it with the desired revision.
4. Null-check the result; a null pointer means the plugin is missing, too old, or the
   revision is unknown.

The bundled convenience helper does all of this:

- `include/VRAPI/CSinterface001.h` (the interface contract; the only file consumers need)
- `src/VRAPI/CSinterface001.cpp` (optional `GetCSInterface001()` fetch-and-cache helper)

The helper requests its compiled header's revision, currently 4. CSX documents
`getBuildNumber() >= 10` as the condition for calling the revision-4 preflight.
Open Shaders 2.26.0 reports build 9 with `SampleWind` in that slot, and this build
also reports 9, so consumers that follow the rule do not call the preflight on
Open Shaders.

### Consumer licensing

`CSinterface001.h`, `CSinterface001.cpp`, `OSWindTypes.h`, `OSInterface001.h` and
`src/OSAPI/OSInterface001.cpp` are licensed under
LGPL-3.0-or-later (see `COPYING.LESSER`). All other files remain under
the project's default license. Consult the license text for the terms
that apply to your use.

## Threading Model

Getters and wind sampling are safe from any thread. Setters may also be called from any thread: the value is
staged atomically and applied on the render thread at the start of the next frame, exactly
as if it had been edited in the in-game menu. A getter called immediately after its setter
may still return the previous value until that frame boundary passes.

The revision-4 preflight reads a snapshot the render thread publishes each frame
once any plugin has called the preflight. It returns `kBlocked` until two
consecutive snapshots agree, and from a pending upscaling API change until two
snapshots after it applies, so a caller retries on a later frame. Menu edits made
after a snapshot are not reflected until the next one.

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
  (automatic selection), the getter reports `kJ`, since the ABI has no Auto value.
  The revision-4 preflight treats requesting a profile while on Auto as a change.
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
  (revision 4): Evaluates the target against the last stable VR frame snapshot.
    - `kApply = 2`: call `SetVRUpscalingTransitionProfileForMethod` with the same
      arguments. It is staged like any other setter.
    - `kNoChange = 1`: the target already matches; do not call the setter.
    - `kBlocked = 0`: keep the target and retry on a later frame. It is returned for
      unsupported enum values, unavailable DLSS, non-VR sessions, the loading, main,
      RaceSex and pause menus, OpenComposite upscaling, a custom scale, a display-size
      change, incomplete PerfMode resources, a pending upscaling API change, and DLSS
      profiles the foveation mode does not support (J and K in Faster mode, for any
      DLSS target).
    - Changes to Render Scale Mode, and method or quality changes while it is on,
      need a restart in this build and return `kBlocked` for the rest of the session.
      With Render Scale Mode off, method, quality and DLSS profile changes apply live;
      with it on, only DLSS profile changes do.

The advisory `CSVRRenderScaleTransitionFade*` constants in the header are retained for
source compatibility only; they have no meaning here.

## Wind

Wind is an Open Shaders feature, not part of CSAP. Its record types are in
`include/VRAPI/OSWindTypes.h`. New wind consumers use the `os.wind` service from
[OSAP](#open-shaders-api-osap), which has the two methods below.

Open Shaders 2.26.0 put wind at CSAP revision-4 slots 22 and 23 (counting from
zero). Slot 22 is now the transition preflight, so a consumer built against 2.26.0
must not call `SampleWind` there. Slot 23 still holds
`SampleWindExcludingHavokImpulses` for those consumers; CSX does not have it.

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

- `SampleWindExcludingHavokImpulses`: Returns `wind`, the full visual sample,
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
    sampler does not automatically discover every Havok event.

## Open Shaders API (OSAP)

OSAP carries Open Shaders-only features.

- Target plugin name: `CommunityShaders`
- Message type: `0x4F534150` (`"OSAP"`, `OSPluginAPI::OSMessage::kMessage_GetInterface`)
- Message: `OSMessage` starts with `structSize` and `messageVersion`; the provider
  fills `GetApiFunction` and ignores a message smaller than it expects.
- Supported revisions: `1` (and `0` for "latest"); `GetBuildNumber()` returns `1`

Include `include/OSAPI/OSInterface001.h`, compile `src/OSAPI/OSInterface001.cpp`,
and call `OSPluginAPI::GetOSInterface001()` on `kPostPostLoad` or later; Open
Shaders registers its listener during `kPostLoad`, so an earlier request can
miss it. It returns `nullptr` when Open Shaders is absent.

`IOSInterface001::GetService(name, revision)` returns a typed service or
`nullptr`. A service revision never changes; a new layout gets a new revision.
Service interfaces use only plain virtual methods with standard-layout
arguments and never overload a virtual, which MSVC would reorder.

### `os.wind` revision 1

`IOSWindService001` has `SampleWind` and `SampleWindExcludingHavokImpulses`, as
described in [Wind](#wind). Both return `false` until wind has run.

### `os.actions` revision 1

`IOSActionsService001` lets a plugin open, close or watch Open Shaders' menus,
editors and toggles, and suppress its hotkeys, by stable string ids. Every method is safe from any thread and never waits
for a frame. Ids are registered during `kPostPostLoad`, so enumerate them and
set hotkey masks from `kDataLoaded` on.

| Action id             | Target                                                                                                     |
| --------------------- | ---------------------------------------------------------------------------------------------------------- |
| `menu.main`           | The Open Shaders menu                                                                                      |
| `menu.editor`         | The CS Editor window                                                                                       |
| `overlay.performance` | The performance overlay                                                                                    |
| `effects.enabled`     | Open Shaders effects (the shader cache)                                                                    |
| `effects11.enabled`   | Effects 11 as the post-processing pipeline (Effects 11 builds only); unavailable without a loadable preset |
| `effects11.editor`    | The Effects 11 preset editor (Effects 11 builds only)                                                      |

- `GetActionCount`/`GetActionId(index)` and `GetHotkeyCount`/`GetHotkeyId(index)`
  enumerate the ids, which stay valid for the process lifetime. More ids may be
  added; an id is never renamed.
- `GetActionState(id)` returns `kUnavailable`, `kInactive` or `kActive` from a
  snapshot taken once per frame. `GetStateGeneration()` increments whenever any
  state changes. Every action reads
  `kUnavailable` until the first frame.
- `RequestActionActive(id, active, &ticket)` queues the change and returns
  `kPending` with a ticket; it applies at the next frame. `kUnknownId`,
  `kUnavailable` (including every action before the first frame) and `kQueueFull`
  (64 requests already waiting) are returned immediately with no ticket.
  `PollRequest(ticket)` returns `kPending` while queued or being applied (poll
  again), then `kOk`, `kUnavailable` (the action could not change, for example
  during first-time setup or while the editor asks to keep unwritten changes) or
  `kFailed`. A result is kept for at most 600 frames, and only the latest 256
  across all plugins are kept; an older ticket reads `kExpired`.
- Hotkey ids are the menu's hotkey setting names (`ToggleKey`,
  `CSEditorToggleKey`, `EffectToggleKey`, `OverlayToggleKey`,
  `Effects11ToggleKey` and so on). `SetHotkeyEnabled(pluginName, id, enabled)`
  sets that plugin's mask without changing the player's binding. A hotkey runs
  only while no plugin disables it; pass the same `pluginName` to release it. `IsHotkeyEnabled(id)` reports the combined result.

Devbench exposes the same service as `openshaders.osactions` for testing.

## Compatibility Guidance

- Always null-check the API pointer and treat a missing API as optional integration.
- CSAP follows CSX. Open Shaders accepts a new CSAP revision only after copying
  CSX's layout for it, and adds no methods of its own to CSAP.
- Settings changed through this API are persisted with Open Shaders' own settings when
  the user saves them in the menu; the API does not force a save itself.
- Setters targeting a feature the user disabled at boot are ignored (and logged); the
  corresponding getter continues to report the stored value.
