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

The bundle also includes `MaximumEdge.cmd`. Run it from an installed Data
tree, or pass the Skyrim directory as the first argument when using a mod
manager. The second argument accepts `fg` or `nofg`. For example, launch
`MaximumEdge.cmd "D:\Games\Skyrim Special Edition" fg` through the same mod
manager profile as SKSE. This sets process-local launch options. It does
not install mods or edit INIs. `OPENSHADERS_NATIVE_FG=1` also requests FG.
The default is off. Change it live in **Del → Framegen**.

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

The viewer uses Windows SDK DXC and DXR 1.1. The default `SDX_FSR=AUTO`
checks the Open Shaders SDK headers, runtime hashes and AMD notices. CMake
packages matching providers in the viewer's own FidelityFX folder along
with `fsr-runtime.txt`. A missing or incompatible automatic pair leaves the
built-in scaler available. Set `SDX_FSR=ON` to require the pair or
`SDX_FSR=OFF` for built-in scaling only. The viewer inherits the Tracy build
switch. Set `OS_NATIVE_RENDERER=OFF` to omit the dependency and native mode.

## Ownership and coverage

| Stage | Runtime behavior |
| --- | --- |
| A | The early loader selects one listener before registering Open Shaders hooks. The viewer owns its device, GPU resources, window, presentation and histories. |
| B | The plugin sends camera, cell, environment, lights, geometry, material bindings, poses, morphs, HUD and effects over a PID-scoped v14 channel. The observer retains engine references on the game side. The viewer accepts complete copied data and invalidates history on transitions. |
| C | The observer prioritizes the selected player rig and equipment, reuses matching bone palettes, keys attachments by actor and shape, and pages landscape acquisition per cell. The viewer keeps stable geometry, updates writable ranges, and skins and refits posed meshes. |
| D | Live bindings and explicit swaps take priority. Separate object and LAND indexes can recover missing TXST metadata from unambiguous diffuse names when existing maps agree. The viewer resolves loose and supported archive assets, PBR definitions, terrain layers, complex materials and character maps. Ordinary lighting UV transforms travel with the pose. |
| E | The primary pass records hit and material data for every internal pixel before secondary sampling. Native raster effects use native depth. Reconstruction rejects cross-instance taps and reduces reflection bleed across metallic boundaries. |
| F | The viewer resolves direct light, colored visibility, diffuse GI, ambient occlusion and reflections on its own DXR scene. Each signal has its own sampling pattern, filter and history age. |
| G | Forward effects use hardware depth from the native primary pass, a layer receiver and nearby reconstructed GI. Fire, water, simulated particles and optional volumetric lighting share scene lighting data. |
| H | The viewer supplies scene color, reversed depth, motion, projection jitter and reactive masks. FSR upscaling and interpolation have separate failure handling. The overlay and gameplay HUD are composed at presentation resolution. |
| I | The observer can reduce the Skyrim viewport and suppress redundant world lighting and shadow draw calls during confirmed native presentation. It keeps gameplay, animation, the depth pass and menu rendering active. |
| J | The Maximum Edge launcher, Del panel, native profile, diagnostic views and frame counters operate in the native session. The viewer targets 60 source frames per second with FG on or off. |

The v14 channel is private to this build. Poses are 144 bytes and contain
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
the placement index to a 64-bit identity, owning form, mesh and caster flags. Depth is
the existing reversed projection. This record represents opaque and accepted
alpha-tested surfaces. Transparent draws remain a separate pass.

## Raytraced Illumination

The reference is [feat/dx12 at 6f25d4b](https://github.com/edgy-the-hedgy/open-shaders/tree/6f25d4b617a6678f45d5fc859ccebeab88b71e1a).
The viewer seeds the lighting controls from the user's saved
`DX12.RaytracedIllumination` JSON when present. It converts the sun's angular
diameter to a disk radius, remaps AO types and recognizes legacy filter
settings. It does not merge live preset overrides. A saved native profile
at `%LOCALAPPDATA%\OpenShadersNative\graphics-v1.ini` overrides the seed.
Use **Profile → Save** to persist native controls. The standalone
SkyrimDX12 profile and the Open Shaders settings file stay untouched.

| Signal | Sampling default | Reconstruction | History limit |
| --- | --- | --- | --- |
| Direct and shadows | Full, one stochastic lamp sample | Native | 16 |
| Diffuse GI | Quarter | Native | 8 |
| AO | Quarter and checkerboard | Performance | 32 |
| Reflections | Checkerboard | Performance | 2 |

**Rays** exposes density and reconstruction separately. Off keeps the sparse
coverage fill but disables denoising. Performance uses a smaller neighborhood.
Native validates fractional reprojection taps individually and uses a wider
neighborhood while history settles. Reset restores tuning
for one signal and keeps its mode and pattern. Adaptive sampling is opt-in.
Admission during cell warmup can still defer secondary work. The sampling
phase advances on real inputs. Combined quarter and checkerboard tracing
rotates across eight source frames. GI and AO share overlapping diffuse
queries. Water uses up to two history samples.

### Direct light and shadow coverage

The v14 observer scans both live light lists, the equipped light and placed
LIGH records in its current, attached, persistent and sky reference pages.
The fallback records can supply a source without a loaded mesh. A live
source takes precedence over its placed record. Light and pose records
carry the reference FormID so a nearby wall cannot inherit a lamp's fixture
clearance. The observer keeps room membership and stabilizes flicker before
the viewer applies its flame response.

The viewer accepts 2,048 runtime lamps and reserves 64 particle and 64
emissive slots. Particle lamps can use spare runtime slots. Each receiver
intersects three slab masks. The direct pass evaluates the receiver's BRDF
for the full list and traces up to four contribution-weighted lamp samples.
Non-casting lamps contribute without spending that budget. Negative emitters
use separate visibility. The six strongest casting lamps and one weighted
sample of the rest estimate light lost to moving blockers. Short contacts
read the full primary depth grid, including across thread-group boundaries.
Lamp measurements use 64 directions to estimate fixture clearance and detect
a single enclosing object within 128 game units.

**Direct replacement** selects the separate visibility pass in live RT
illumination mode. Switching it off uses per-lamp shading. The observer
reads the saved runtime grouping and prepared exclusion radii only when
`DX12.RaytracedIllumination.direct.enabled` is explicitly false at launch.
Changing the viewer toggle does not restart the observer. **Shadows** turns
off shadow filtering and secondary visibility tests independently of GI.
The native interior sun still requires a mapped pane or an allowed opening.

### Reconstruction and forward effects

Direct visibility has its own history for colored lamp light, sun and moving
blockers. Reprojection checks placement, normal, depth and lamp intensity.
Moving receivers cap history at six frames and moving blockers at eight.
Performance uses filter spacings of one and two pixels. Native adds four
and eight pixels, omitting the widest step on settled receivers. Material
textures, highlights and emission stay on their original receivers.

Diffuse GI measures lighting changes on a 16×16 tile grid. Reprojection
uses the sampled diffuse direction and secondary object motion. Reflections
use projected hit motion. AO can run without the GI grid. After temporal
accumulation, two cross-tile passes filter compatible surfaces using depth,
plane, normal and hit-distance guides. One-frame settings preserve the
current observation for the next input. Generated frames do not age history.

Three camera-centered 96³ volumes supply visibility to fog, precipitation,
particles, grass, water, first-person equipment and translucent layers.
Their cells span 8, 24 and 80 game units. Each frame refreshes one eighth of
each grid. The lookup excludes invalid cells and renormalizes the remaining
weights. The viewer stages the Water Effects caustics atlas next to the EXE.

At internal resolution the lighting input uses 44 bytes per pixel and each
of two indirect histories uses 28. Direct replacement adds 72 bytes per pixel
for response, scratch and histories. Together with the 32-byte primary grid
this is about 403 MiB at 1920×1080 or 1.58 GiB at 3840×2160. The forward
volumes add about 20 MiB. These figures exclude geometry, material textures,
frame targets, acceleration structures and upscaler resources. If the direct
buffers exceed the GPU budget the viewer falls back to per-lamp visibility.

**Dev** can show metallic, roughness, material AO, emission, motion,
reconstructed GI, reflections and AO visibility. The fresh sample and
history views show GI in red, AO in green and reflections in blue. The
motion view centers zero motion at mid-gray in red and green and marks
rejected history in blue. Diagnostic colors are composed after history
storage. Select the viewer process `SkyrimDX12.exe` in a capture tool.
Compare the source counter with presented FPS before attributing a gain
to faster scene rendering.

## Presentation and recovery

The native source target is 60 Hz. With interpolation, a successful pair
uses two output slots. A reset or failed midpoint keeps the source period.
The upscaler uses automatic exposure and unjittered render-pixel motion.
Menus use the Skyrim client image with synchronized presentation. A camera
cut, a new generation, a source change, a size change or a long gap resets
history. Interpolation failure keeps a working upscaler active. Failed
upscaling leaves built-in scaling available.

A focused, visible viewer renews the host reduction only on successful
native source presents with a fresh pose. The viewport request expires
after 180 ms. At the next projection update the host restores the saved
dynamic resolution state. The observer separately clears permission on
menu and load events. Batch hooks require all three expected SE/AE calls
to be intact. They filter ordinary world lighting and shadow-map draws
while retaining marked skinned, face, hair, tree animation and decal passes.
Set `SDX_HOST_DRAWS=1` to keep host draws while retaining viewport scaling,
or `SDX_LIGHT_HOST=0` to keep both the original viewport and draw path.

## In-game checks

Use `OpenShaders.log` to find the native startup decision, viewer PID and
periodic coverage counters. A sent snapshot describes the publisher's work.
Compare it with the viewer's source and resident counts to identify admission
or residency delays. Skips include intentionally omitted or unsupported draws.

| Scene | Inspect |
| --- | --- |
| Dragonsreach save 292 | Enter, rotate, walk, draw a weapon, change armor and switch perspective. Compare player and playerSkipped with visible pieces and motion. |
| Exterior cell boundary | Watch terrain quadrants, seams, distant buildings, cutout trees, grass and moving actors while crossing and returning. |
| Material comparison | Check base color, normals, roughness, metallic, emission, skin tint, glints, projected materials and scrolling UVs against the saved renderer. |
| Lighting | Compare the four signal views with the same save and time of day. Toggle character visibility and casting separately, inspect glass tint and switch the GI filter without changing density. |
| Presentation | Compare source and output FPS with FG off and on. Inspect camera cuts, rapid armor motion, particles against walls, the HUD and menu text. |
| Recovery | Compare the host with both compatibility overrides. Check menu recovery, lost focus, a stopped viewer and a fresh launch. |
| Session changes | Load another save, open a menu, return to gameplay and restart. Check source transitions, history resets and recovery of the saved mode. |

The scene stream remains bounded at 6,144 meshes, 16,384 placements, 16,384
bones, 192 MiB of geometry and 16 MiB per packed stream. Saturation can defer
or omit content. Matching equipment can reuse a previous immutable binding
for up to eight capture sequences during readback. A changed rig, gear key
or generation invalidates it. Missing alpha masks can delay visibility.
Ambiguous TXST matches, unsupported geometry, generated textures and custom
mod shaders still need visual comparison.

## Differences from the reference

The viewer uses inline DXR and owns its primary camera. The character
visibility control applies to secondary hits. The primary draw stays visible
because there is no raster character buffer behind it. The host still
prepares world draws and shadows and gates eligible submissions.

Detached cells are not preloaded. Sampling, packed motion guides and the
mirror-plane approximation for reflection motion can differ from the
reference. Forward cells estimate lamp visibility with two rays when more
than two lamps overlap. Unmatched translucent layers retain authored ambient
fill for indirect light. Native filter results, visual coverage and timing
still need comparison in the same saves at the same internal resolution.
