# Native Renderer on SE/AE

Open Shaders hosts both the SKSE observer and an in-process DX12 renderer.
The game keeps its own window, simulation, input and mod interfaces. A
private DLL owns the DX12 device, queues, swap chain, histories and a
click-through window on the game's monitor. A separate executable or SKSE
plugin is unnecessary. The ordinary deferred, RT Shadows and Raytraced
Illumination modes keep their existing startup path.

## Start a session

1. Build the usual x64 AIO with `OS_NATIVE_RENDERER=ON` (the default on this
   branch). Use the complete AIO, including the versioned directory under
   `SKSE/Plugins/CommunityShaders/Native/`. A DLL-only copy is insufficient.
   Use borderless/windowed Skyrim so the renderer can cover the host.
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
5. Press **Del** in the native session for the renderer panel. Inspect the image
   source, resident textures, placement counts and source FPS. Only **Native
   DX12** demonstrates independent rendering. **Skyrim image** is host capture.

The bundle also includes `MaximumEdge.cmd`. Run it from an installed Data
tree, or pass the Skyrim directory as the first argument when using a mod
manager. The second argument accepts `fg` or `nofg`. For example, launch
`MaximumEdge.cmd "D:\Games\Skyrim Special Edition" fg` through the same mod
manager profile as SKSE. This sets process-local launch options. It does
not install mods or edit INIs. `OPENSHADERS_NATIVE_FG=1` also requests FG.
The default is off. Change it live in **Del → Framegen**.

The plugin checks the shader payload, loads the private
`OpenShadersNative.dll` by absolute path and checks its bundle identifier
and interface sizes before registering the observer. Failed preflight
leaves normal Open Shaders startup available. After observer registration,
a renderer fault restores Skyrim's own window. Restart to return to the
saved Open Shaders mode. VR keeps the original startup.

## Build and update

CMake obtains [SkyrimDX12 at c49cfc3](https://github.com/edgy-the-hedgy/skyrimDX12/tree/c49cfc3f8481fcfd0a5839d96a06f29b9931e520).
The Git client needs read access. For offline use set
`FETCHCONTENT_SOURCE_DIR_OS_SDX` to a local Git checkout containing that exact
commit. Configuration exports the commit into the build directory, applies
`native/patches` there and builds the observer with the plugin's CommonLib.
Local edits in the dependency checkout are ignored. Updating a patch or pin
selects a fresh build and deployment directory. Deploy the plugin, module,
shader directory, provider payload and the three files under
`textures/communityshaders/nativepbr` together. The native directory also
includes the pinned MIT notice, source credits, adapter GPL and Skyrim
host permission. The upstream checkout and standalone distribution are
unchanged.

The renderer uses Windows SDK DXC and DXR 1.1. The default `SDX_FSR=AUTO`
checks the Open Shaders SDK headers, runtime hashes and AMD notices. CMake
packages matching providers in the renderer's own FidelityFX folder along
with `fsr-runtime.txt`. A missing or incompatible automatic pair leaves the
built-in scaler available. Set `SDX_FSR=ON` to require the pair or
`SDX_FSR=OFF` for built-in scaling only. The renderer inherits the Tracy build
switch. Set `OS_NATIVE_RENDERER=OFF` to omit the dependency and native mode.

## Ownership and coverage

| Stage | Runtime behavior |
| --- | --- |
| A | The early loader selects one listener before registering Open Shaders hooks. The renderer owns its device, GPU resources, window, presentation and histories. |
| B | The plugin sends camera, cell, environment, lights, geometry, material bindings, poses, morphs, HUD and effects over a process-local v17 channel. The observer retains engine references on the game side. The renderer accepts complete copied data and invalidates history on transitions. |
| C | The observer prioritizes the selected player rig and equipment, reuses matching bone palettes, keys attachments by actor and shape, and pages landscape acquisition per cell. The renderer keeps stable geometry, updates writable ranges, and skins and refits posed meshes. |
| D | Live bindings and explicit swaps take priority. Separate object and LAND indexes can recover missing TXST metadata from unambiguous diffuse names when existing maps agree. The renderer resolves loose and supported archive assets, PBR definitions, terrain layers, complex materials and character maps. Ordinary lighting UV transforms travel with the pose. |
| E | The primary pass records hit and material data for every internal pixel before secondary sampling. Native raster effects use native depth. Reconstruction rejects cross-instance taps and reduces reflection bleed across metallic boundaries. |
| F | The renderer resolves direct light, colored visibility, diffuse GI, ambient occlusion and reflections on its own DXR scene. Each signal has its own sampling pattern, filter and history age. |
| G | Forward effects use hardware depth from the native primary pass, a layer receiver and nearby reconstructed GI. Fire, water, simulated particles and optional volumetric lighting share scene lighting data. |
| H | The renderer supplies scene color, reversed depth, motion, projection jitter and reactive masks. FSR upscaling and interpolation have separate failure handling. The overlay and gameplay HUD are composed at presentation resolution. |
| I | The observer can bypass stable world pass construction, omit covered casters before batching and filter individual submissions. Skyrim retains animation, readback, depth and menu work. |
| J | The optional SKSE launch script, Del panel, native profile and frame counters operate in the native session. The renderer targets 60 source frames per second with FG on or off. |

### Game inputs and asynchronous delivery

At data load the observer indexes active plugins, TXST and LAND records once. A worker
indexes loose and archived DDS sources while DX12 initializes and warms
pipelines. Resolved path sizes guide the texture queue. It favors coverage
maps inside a bounded window and preserves FIFO service every fourth job.
Requests check loose files first, then the native BSA index in plugin
order. A bounded Skyrim resource stream can supply bytes for virtual or
unsupported entries. The renderer decodes and uploads named DDS files
independently of DX11. A missing file uses the material default. Only
generated images and unnamed atlases use the runtime image transport.
Compatible linear and sRGB views share one DX12 allocation and mip chain.
The ordinary Open Shaders FXC compilation queue stays idle in native sessions.

The observer reads engine render passes before graphics API submission.
A 24-byte record carries a generation-tagged ticket, separate color and
shadow techniques and flags, alpha coverage and the shadow map mode. An absent, contended or expired
record leaves the scene-graph acquisition path available. Recently observed
movers get up to a quarter of the adaptive refresh quota. Scene traversal
continues across other objects and off-camera casters.

Engine references stay on the game side. The SKSE task snapshots active
ranges, then a single outstanding publication job transfers the copied
frame and owned geometry suffix. Backpressure reduces subsequent capture
work. A rejected suffix returns to the producer before new definitions
are appended. DX12 consumes complete frames on its own thread. The private
renderer module and plugin share only plain data, callbacks and versioned
memory mappings. The pass format is independent of the host graphics API.
The current SE/AE projection, readback and presentation adapters use DX11.

The v17 channel is private to this build. Poses are 144 bytes and contain
independent UV scale/bias and first-person projection scale. The observer
samples both FOV values for the active first-person rig. The renderer adjusts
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

### Native composition

DXR produces linear lighting and projected reversed Z for each internal
pixel. In a hybrid frame `NativeCompositePS` copies HDR radiance and writes
the same depth into D32 before DXIL mesh, fire, particle and other forward
draws. Those draws use the primary camera's projection and jitter. Hardware
depth testing rejects hidden layers. The upscaler keeps the original depth
guide, motion and reactive inputs. No host depth, color or ray marching is
needed to reconcile opaque and raster visibility.

Frames without forward layers skip the extra HDR copy. Under memory
pressure the renderer can use in-place HDR blending with the depth-only
resolve. A separate FP16 RGBA target costs about 16 MiB at 1080p or 63 MiB
at 4K. The HUD is composed at output resolution.

**Lighting mode** offers RT illumination, Reference DXR and DXR only.
Reference DXR bypasses the spatiotemporal lighting filters. DXR only also
skips raster world effects in the lit view. The HUD, post-processing and
display pass remain active. Diffuse and glossy paths each accept one to
three bounces. Both default to one. Multi-bounce diffuse paths bypass the
single-hit radiance cache. AO and motion guides describe the first hit.

## Raytraced Illumination

The reference is [feat/dx12 at 6f25d4b](https://github.com/edgy-the-hedgy/open-shaders/tree/6f25d4b617a6678f45d5fc859ccebeab88b71e1a).
The renderer seeds the lighting controls from the user's saved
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

The v17 observer scans both live light lists, the equipped light and placed
LIGH records in its current, attached, persistent and sky reference pages.
The fallback records can supply a source without a loaded mesh. A live
source takes precedence over its placed record. Light and pose records
carry the reference FormID so a nearby wall cannot inherit a lamp's fixture
clearance. The observer keeps room membership and stabilizes flicker before
the renderer applies its flame response.

The renderer accepts 2,048 runtime lamps and reserves 64 particle and 64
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
Changing the renderer toggle does not restart the observer. **Shadows** turns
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
weights. The renderer stages the Water Effects caustics atlas beside the renderer DLL.

At internal resolution the lighting input uses 44 bytes per pixel and each
of two indirect histories uses 28. Direct replacement adds 72 bytes per pixel
for response, scratch and histories. Together with the 32-byte primary grid
this is about 403 MiB at 1920×1080 or 1.58 GiB at 3840×2160. The forward
volumes add about 20 MiB. These figures exclude geometry, material textures,
frame targets, acceleration structures and upscaler resources. If the direct
buffers exceed the GPU budget the renderer falls back to per-lamp visibility.

**Dev** can show metallic, roughness, material AO, emission, motion,
reconstructed GI, reflections and AO visibility. The fresh sample and
history views show GI in red, AO in green and reflections in blue. The
motion view centers zero motion at mid-gray in red and green and marks
rejected history in blue. Diagnostic colors are composed after history
storage. Select `SkyrimSE.exe` and its DX12 queue in a capture tool.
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

The game keeps focus. Only a successful visible DX12 source frame with
fresh poses and admitted geometry renews gameplay ownership. Interpolated
frames cannot renew it. The next host projection targets a minimum
320×180 gameplay viewport while preserving aspect ratio. The lease expires
in 180 ms. Focus loss, loading and menu events revoke permission. The
next projection restores Skyrim's original resolution state.

The renderer acknowledges individual placements after native submission.
Sharing a mesh alone cannot authorize skipping a draw. The observer checks
the ticket, material, technique, flags, and color or shadow coverage against
the presented frame. Skinned draws need a current pose, cutouts need their
mask and blended layers need a DX12 raster submission. Eligible water,
terrain, solid, animated and shadow passes can also skip DX11 submission.
Ambiguous tickets, GPU readback, depth work, decals, refraction and
unconfirmed vegetation or particle draws keep their host paths.

### World and shadow preparation

In a native gameplay session the observer can return an empty lighting
list for a rigid world placement. First it watches a real single-pass
list reach the draw hook. A retained use of that pass, including depth
or UI work, cancels the sample. The next request must match the placement,
material, geometry buffer, pass state and main world accumulator. A current
DX12 acknowledgement is still required. Texture candidates and capture
hints continue to flow on skipped requests.

For shadow maps the engine still maintains the per-frame pass list.
The observer can drop an eligible caster before Skyrim adds it to the
batch. The renderer must have a usable acceleration structure, caster
mask and active DXR direct shadows. Directional maps require captured
sunlight, other projected maps require an eligible spot and paraboloid
or cube maps require an eligible point light. These checks identify the
light family. The pass does not carry an individual light ID. The shadow
scheduler, cascade counters, batch drains and shadow masks stay active.

The observer samples the real path again at least every 32 host frames,
staggered by geometry. Menu transitions and loss of presentation invalidate
the samples. If the lease expires after a draw was skipped, the primary
swap chain holds that partial frame until the next complete host frame.
A busy cache slot, changed material, missing proof or a
third-party hook at either property slot keeps the corresponding builder
active. The submission hook can still filter individual covered passes.

In the log, **skipped world lists** counts omitted lighting list builds and
**shadow batches** counts individual caster lists withheld from batching.
The separate **DX11 world passes** line only counts calls that reached
the submission hook. Compare CPU time in the same scene with each override.

### Host texture memory

The native session installs its texture hooks at SKSE post-post-load.
They stay passive until the shared 1×1 textures have been validated.
The renderer prepares its pipelines and indexes TXST paths, archive
members and loose DDS metadata on a background worker. The initial
index advertises up to 65,536 world paths. A later successful decode can
add a path missed during indexing. Virtual DDS payloads use one open
stream from the size check through the read into DX12's CPU buffer.

**First use.** Once DX12 is ready, an indexed material can take a shared
white, flat-normal or black placeholder before Skyrim's texture loader
creates or caches a full-size image. This applies during a focused world
load and during native gameplay. Pre-load and new-game windows expire
after 90 seconds. Successful load and loading-screen close start a
three-second handoff window. Native ownership, failed loads and other
menu entry close the window. The host can keep the last acknowledged
loading image during a 180 ms handoff. A frame already using placeholders
can finish after the deadline and is discarded before presentation resumes.

The observer associates the original name with the durable material
field. It also recognizes scoped texture-set results on the loader's
stack. Direct requests must target the actual material field. The
engine can still distinguish, copy and restore materials that share the
same placeholder. The normal cache never receives an instruction to
store a dummy under an original DDS name.

**Existing textures.** Only a completed DX12 upload fence permits
releasing an existing large file-backed DX11 binding. Skipped lighting
passes supply candidates in bounded batches. This covers diffuse, normal,
glow, height, environment mask and additional LAND layer pairs.

**Fallback.** Missing, rejected, unsupported and unindexed requests retain
the normal loader. Index entries describe availability and cannot ensure
a DDS will decode. A decode or upload rejection blocks further early use
until successful residency. Visible host draws restore the source by
name. A bounded lookup reuses recovered textures through the current
host frame. Concurrent misses can fall back to Skyrim's own cache without
waiting on another worker. The next host Present drops those temporary
references. Alpha masks, previews, actor
materials, generated images, render targets, cubemaps and third-party
loads can still require real DX11 textures. Other owners may retain
existing cache entries. No global cache is flushed.

The log counts redirects before upload, repeat requests avoided, direct
requests intercepted, shared restores and rejections. These counts can
overlap. Measure VRAM separately because other owners can keep a texture alive.

### Presentation fallback

During ownership the primary DX11 swap chain flushes retained work and
probes device status with a test Present. Other swap chains, special flags
and the fallback path forward normally. Supported single-sample RGBA8 and
BGRA8 menu buffers cross two shared GPU textures with independent fences.
Skyrim skips busy slots. Only a successful native menu flip authorizes
suppression of the host menu flip. Unsupported formats or a late handoff
fall back to Windows capture and then the original Skyrim window.

The renderer leaves process affinity and DPI policy alone. A delayed image
can be hidden while the host resumes. The watchdog revokes native ownership
on timeout and never terminates Skyrim. Unretired GPU work can keep its
private thread and resources until device removal or process exit.

| Override | Effect |
| --- | --- |
| `SDX_HOST_DRAWS=1` | Keep the gameplay draw and Present paths while allowing viewport scaling. |
| `SDX_HOST_PREPARATION=0` | Keep both pass builders and batch registration. Individual draw filtering stays active. |
| `SDX_HOST_SHADOWS=1` | Keep all host shadow batches and submissions while continuing to observe casters. |
| `SDX_HOST_EARLY_TEXTURES=0` | Require completed DX12 residency before redirecting host requests. |
| `SDX_HOST_PLACEHOLDERS=0` | Keep original DX11 texture requests and material bindings. |
| `SDX_LIGHT_HOST=0` | Keep the original gameplay viewport, draws and Present. |

## In-game checks

Use `OpenShaders.log` to find the native startup decision, renderer thread ID and
periodic coverage counters. A sent snapshot describes the publisher's work.
Compare it with the renderer's source and resident counts to identify admission
or residency delays. **Sidecar to scene (ms)** uses QPC from submission
of a complete capture to scene preparation. It excludes game capture and
display latency. Tracy's **Sidecar to decoded snapshot (ms)** stops at
reader decode. Skips include intentionally omitted or unsupported draws.

| Scene | Inspect |
| --- | --- |
| Dragonsreach save 292 | Enter, rotate, walk, draw a weapon, change armor and switch perspective. Compare player and playerSkipped with visible pieces and motion. |
| Exterior cell boundary | Watch terrain quadrants, seams, distant buildings, cutout trees, grass and moving actors while crossing and returning. |
| Material comparison | Check base color, normals, roughness, metallic, emission, skin tint, glints, projected materials and scrolling UVs against the saved renderer. |
| Lighting | Compare the four signal views with the same save and time of day. Toggle character visibility and casting separately, inspect glass tint and switch the GI filter without changing density. |
| Presentation | Compare source and output FPS with FG off and on. Inspect camera cuts, rapid armor motion, particles against walls, the HUD and menu text. |
| Recovery | Compare the host with each compatibility override. Check menu recovery, lost focus, a stopped renderer and a fresh launch. |
| Session changes | Load another save, open a menu, return to gameplay and restart. Check source transitions, history resets and recovery of the saved mode. |

The scene stream remains bounded at 6,144 meshes, 16,384 placements, 16,384
bones, 192 MiB of geometry and 16 MiB per packed stream. Saturation can defer
or omit content. Matching equipment can reuse a previous immutable binding
for up to eight capture sequences during readback. A changed rig, gear key
or generation invalidates it. Missing alpha masks can delay visibility.
Ambiguous TXST matches, unsupported geometry, generated textures and custom
mod shaders still need visual comparison.

## Differences from the reference

The renderer uses inline DXR and owns its primary camera. The character
visibility control applies to secondary hits. The primary draw stays visible
because there is no raster character buffer behind it. Skyrim still runs
scene traversal, culling, multi-pass and animated world preparation,
shadow scheduling and any draws without matching native coverage.

Detached cells are not preloaded. Sampling, packed motion guides and the
mirror-plane approximation for reflection motion can differ from the
reference. Forward cells estimate lamp visibility with two rays when more
than two lamps overlap. Unmatched translucent layers retain authored ambient
fill for indirect light. Native filter results, visual coverage and timing
still need comparison in the same saves at the same internal resolution.
