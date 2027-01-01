# Native Renderer on SE/AE

This branch builds a native SKSE observer into Open Shaders and stages a separate
SkyrimDX12 executable. Gameplay draws from a copied scene, with no Skyrim color,
G-buffer, motion or depth input to the native opaque pass. The viewer can still
show the Skyrim image for menus, loading, manual comparison and fallback. The
game must remain running, with a working DX11 window and live scene updates.

## Start a session

1. Build the usual x64 AIO with `OS_NATIVE_RENDERER=ON` (the default on this
   branch). Use the complete AIO, including the versioned directory under
   `SKSE/Plugins/CommunityShaders/Native/`. A DLL-only copy is insufficient.
   Use borderless/windowed Skyrim so the viewer can cover the host.
2. Disable the separate `SkyrimDX12Observer.dll` if installed. Keep the Open
   Shaders plugin enabled. Start SKSE as usual. The standalone SkyrimDX12
   launcher disables Open Shaders and supplies a different observer.
3. Choose **DX12 Mode → Native Renderer (next launch)** and restart Skyrim.
   This creates `SKSE/Plugins/CommunityShaders/NativeRenderer.next`. Switching
   back to another choice before exiting cancels it. SKSE consumes the file
   before starting the observer. The following launch uses the previous
   Open Shaders configuration even if the native session crashed.
4. For repeated native launches set `OPENSHADERS_NATIVE=1` in the environment
   inherited by SkyrimSE.exe. Set it to `0` to consume any pending request
   and use the saved mode. Unset it for normal one-launch selection.
5. Press **Del** in the native session for the viewer panel. Inspect the image
   source, resident textures, placement counts and source FPS. Only **Native
   DX12** demonstrates independent rendering. **Skyrim image** is host capture.

The plugin checks the paired viewer and shader set before registering its
native listener. If preflight fails, the regular plugin still starts. Once the
native listener owns the session, a failed viewer launch leaves Skyrim visible.
Restart to re-enable the Open Shaders renderer. VR keeps the original startup.

## Build and update

CMake obtains [SkyrimDX12 at c49cfc3](https://github.com/edgy-the-hedgy/skyrimDX12/tree/c49cfc3f8481fcfd0a5839d96a06f29b9931e520).
The Git client needs read access. For offline use set
`FETCHCONTENT_SOURCE_DIR_OS_SDX` to a local Git checkout containing that exact
commit. Configuration exports the commit into the build directory, applies
`native/patches` there and builds the observer with the plugin's CommonLib.
Local edits in the dependency checkout are ignored. Updating a patch or pin
selects a fresh build and deployment directory. Deploy the plugin, executable
and compiled shader directory together.

The viewer uses the installed Windows SDK DXC, DXR 1.1 and built-in scaling.
The A–E profile leaves vendor FSR providers and experimental DXR extensions
off. The viewer inherits the Tracy build switch. Set `OS_NATIVE_RENDERER=OFF`
to omit the dependency, native choice and executable entirely.

## Ownership and coverage

| Stage | Runtime behavior |
| --- | --- |
| A | The early loader selects one listener before registering Open Shaders hooks. The viewer owns its device, GPU resources, window, presentation and histories. |
| B | The plugin sends camera, cell, environment, lights, geometry, material bindings, poses, morphs, HUD and effects over a PID-scoped v12 channel. The observer retains engine references on the game side. The viewer accepts complete copied data and invalidates history on transitions. |
| C | The observer prioritizes the selected player rig and equipment, reuses matching bone palettes, keys attachments by actor and shape, and pages landscape acquisition per cell. The viewer keeps stable geometry, updates writable ranges, and skins and refits posed meshes. |
| D | Live bindings and explicit swaps take priority. Separate object and LAND indexes can recover missing TXST metadata from unambiguous diffuse names when existing maps agree. The viewer resolves loose and supported archive assets, PBR definitions, terrain layers, complex materials and character maps. Ordinary lighting UV transforms travel with the pose. |
| E | The primary pass records hit and material data for every internal pixel before secondary sampling. Native raster effects use native depth. Reconstruction rejects cross-instance taps and reduces reflection bleed across metallic boundaries. |

The v12 channel is private to this build. Poses are 144 bytes and contain
independent UV scale/bias and first-person projection scale. The observer
samples both FOV values for the active first-person rig. The viewer adjusts
its camera-plane transform, preserving depth. This is an approximation for
mods that replace camera projection or draw hands in a separate depth range.
The renderer uses the same transformed instance for secondary visibility.

The primary grid at `u29` uses 32 bytes per internal pixel, about 63 MiB at
1920×1080 or 253 MiB at 3840×2160, in addition to the existing depth and
lighting buffers. The eight words hold placement and flags, primitive,
barycentrics, motion, normal/roughness/AO, base color/metallic, emission and
scatter. A miss has placement 0xffffffff. The current instance buffer maps
the placement index to a 64-bit identity, mesh and source instance. Depth is
the existing reversed projection. This record represents opaque and accepted
alpha-tested surfaces. Transparent draws remain a separate pass.

## Initial in-game checks

Use `OpenShaders.log` to find the native startup decision, viewer PID and
periodic coverage counters. A sent snapshot describes the publisher's work.
Compare it with the viewer's source and resident counts to identify admission
or residency delays. Skips include intentionally omitted or unsupported draws.

| Scene | Inspect |
| --- | --- |
| Dragonsreach save 292 | Enter, rotate, walk, draw a weapon, change armor and switch perspective. Compare player and playerSkipped with visible pieces and motion. |
| Exterior cell boundary | Watch terrain quadrants, seams, distant buildings, cutout trees, grass and moving actors while crossing and returning. |
| Material comparison | Check base color, normals, roughness, metallic, emission, skin tint, glints, projected materials and scrolling UVs against the saved renderer. |
| Session changes | Load another save, open a menu, return to gameplay and restart. Check source transitions, history resets and recovery of the saved mode. |

The scene stream remains bounded at 6,144 meshes, 16,384 placements, 16,384
bones, 192 MiB of geometry and 16 MiB per packed stream. Saturation can defer
or omit content. Matching equipment can reuse a previous immutable binding
for up to eight capture sequences during readback. A changed rig, gear key
or generation invalidates it. Missing alpha masks can delay visibility.
Ambiguous TXST matches, unsupported geometry, generated textures and custom
mod shaders still need visual comparison. This stage leaves the host alive
for fallback and uses the pinned viewer's lighting. Porting the remaining
Open Shaders illumination and post-processing stack is separate work.
