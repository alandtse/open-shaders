# Native Neural Rendering

Upscaling owns `NeuralRendering`, which evaluates NGX Feature 18 once per rendered eye
inside `Upscaling::Main_PostProcessing`, before DLSS/FSR upscaling, VR submit capture,
and frame-generation input capture. It processes the active render-resolution regions
of `kMAIN` and writes them back into the existing pipeline. NR is not evaluated at
the larger display resolution when render scaling is active.

The implementation owns its render-resolution integration directly and does not
depend on the VR submit-upscaling implementation.

## Enable

Enable Neural Rendering in the Upscaling panel. Its
`Upscaling.neuralRenderingEnabled` setting defaults to `false`.
There is no separate NR feature registration, feature flag, or INI.
The package does not redistribute NVIDIA runtime binaries. Supply
`nvngx_dlssnr.dll` **310.8.x** (or **310.9.x**, see below) under
`Data/Shaders/Upscaling/Streamline/`. NR uses the same
`Streamline::pluginDir` that the existing DLL version check scans.
Initialization or evaluation errors pause NR and appear in the Upscaling panel and
the existing CommunityShaders log. After correcting the error, use **Retry NR**,
toggle NR off/on, or clear the shader cache to retry on the next rendered world
frame. Resource setup and a different **Runtime Build** also permit a retry.
Failed GPU work is retired before releasing the failed runtime. There is no
per-frame automatic retry.

The Enable switch is disabled while the runtime on disk is one the pass would
refuse, and its tooltip names the reason and the fix, so a missing file or a
build outside the validated set is never offered only to latch a failure. The
verdict is re-read when the file changes, so installing a runtime mid-session
unblocks the switch without a restart; an already-enabled feature is never locked
out. The same verdict is drawn under the Streamline DLL table in Backend
Diagnostics, next to the version that table already lists, and DevBench's
`neuralRenderingStatus` reports it as `runtimeAvailability`, `runtimeVersion`,
`runtimeDetail` and `runtimeLoadable`.

Developer mode loads a build the pass would otherwise refuse, so a runtime under
test can be evaluated before it is pinned. It changes nothing about what is
trusted: the version and digest gates still classify the file, the panel shows
`runtime_developer_load` wherever the refusal would be explained, `Runtime::Initialize`
logs the refusal it loaded through, and `RuntimeAvailability::AllowsLoad` is the
one place the exception lives. A missing file is never loadable, and an unverified
build's output is not evidence that a build is correct, only that it ran.

The controls persist under `Upscaling.neuralRenderingTuning`:

| UI control               | Config key               | Range                       | OS default | Evaluation parameter            |
| ------------------------ | ------------------------ | --------------------------- | ---------- | ------------------------------- |
| Style                    | `style`                  | Style 0 / Style 1 / Style 2 | 0          | `DLSSNR.Style`                  |
| Intensity                | `intensity`              | 0–1                         | 1.0        | `DLSSNR.Intensity`              |
| NR Strength              | `overallStrength`        | 0–2                         | 1.0        | none (composite only)           |
| Local Tone Strength      | `localToneStrength`      | 0–2                         | 1.0        | `DLSSNR.LocalToneStrength`      |
| Local Structure Strength | `localStructureStrength` | 0–2                         | 1.0        | `DLSSNR.LocalStructureStrength` |
| Skin Structure Strength  | `skinStructureStrength`  | -1–2 (-1 displays Auto)     | -1         | `DLSSNR.SkinStructureStrength`  |
| Colour Strength          | `colorStrength`          | 0–1                         | 0          | none (composite only)           |
| Use Auto Mask            | `useAutoMask`            | Off / On                    | On         | `DLSSNR.UseAutoMask`            |

Feature 18 clamps Intensity at 1, so settings above 1 load as 1.

NR Strength is not an evaluation parameter: the composite multiplies the local tone and
structure strengths by it, within the two-stop gain limit. Colour Strength is multiplied by it only
up to 1, because amplified colour tints the frame.

Colour Strength is not an evaluation parameter: the composite applies
`ColorStrength` times the model's per-channel colour shift (its change in each
channel minus the luminance-weighted mean, capped at one stop) on top of the
brightness gain, scaled by the category strength and the dynamic-range
protection. At 0 the game's hue and chroma are untouched. The shift is stored
with the gain history, so frames that reuse a gain also reuse the colour.
The shift is rescaled in linear light to leave luminance alone and fades out as the model's
display proxy approaches clipping (peak channel 0.85 to 0.98), because a clipped proxy carries no
usable colour offset. It is multiplicative, so HDR range above the proxy's white is preserved.

The six evaluation parameters are written in `NR::Runtime::Evaluate()`. The runtime reads style,
intensity, tone, structure and skin at every evaluate (checked in game on 310.8 and 310.9.16), so
editing them keeps the Feature 18 handles; only **Use NGX Automatic Mask** recreates them.
Existing config values are preserved when present. Missing or
invalid values use the defaults above and are bounded to the documented ranges.
**Restore NR Defaults** resets all eight controls; **Reset NR History** invalidates
both eye histories without changing tuning.

Developer mode also exposes **Use resolution-scaled NR motion**. It is a
session-only A/B switch and defaults on. The enabled path supplies the NR input
dimensions as `DLSSNR.MVecScaleX/Y`; the disabled path supplies identity
scales (`1.0, 1.0`). Changing the switch invalidates NR history once.

The public [private-contract findings](https://github.com/kibblerz/DLSS5-Reshade-AIO/blob/main/lab/PRIVATE-CONTRACT-FINDINGS.md)
establish Style 0/1/2 and distinguish the runtime callback's double/fixed-point
encodings from the NGX parameter object used here. OS keeps float strength
setters and unsigned Style/boolean setters on that existing NGX route, as used
by the [evaluation contract](https://github.com/bmitch87/DLSS5VKLayer/blob/main/extracted_pipeline_notes.md).
UI ranges follow the [Cost Scaler configuration](https://github.com/xenmods/DLSSNR-Cost-Scaler/blob/main/nvngx_dlssnr.ini);
its strength default of 1.0 does not override existing OS defaults.

### Situation profiles

Every situation Neural Rendering can be in has a profile (`Upscaling.neuralRenderingContexts`:
`normal` and `dialogue` today; `NR::Context::Kind` is where a combat or cutscene situation
would be added). A profile holds `run`, a material `scope` override and a crop `region`
override, and the defaults change nothing: a normal frame and a dialogue frame both follow the
tuning above. `NR::Context::Resolve` picks the situation from the game state each frame and
reports whether it suspends the pass and whether history must be reset;
`NR::Context::EffectiveTuning` applies the situation's overrides to the tuning.

- **Only in dialogue** (the normal profile's `run` false, the dialogue profile's true; default
  off) evaluates NR only while `RE::DialogueMenu` is open and suspends the pass the rest of
  the time. A suspended pass keeps its resources, its runtime and its NGX features, so the
  frame renders exactly as it does with NR off and the next dialogue frame resumes without a
  rebuild. Shown as _Waiting for dialogue_, and in DevBench's `neuralRenderingStatus` as
  `state` `kSuspended` with `dialogueOnly` and `dialogueOpen`.
- **In dialogue, apply Neural Rendering to** (`dialogue.scope`: 0 same as normal, 1
  everything, 2 skin hair and eyes, 3 skin hair eyes and foliage) overrides the material
  scope while dialogue is open. A scope override in any profile binds the by-material lane in
  every situation, at a cost of about 0.04 ms, because Feature 18 latches the `ControlMask`
  binding at creation: a situation change must never rebuild the eye features. A profile
  with no override keeps the selection the by-material setting gives it; when that setting
  is off, the lane carries full-strength mask values, which leaves every pixel unchanged
  where no structure edit is set.
- **In dialogue, crop** (`dialogue.region`: 0 same as normal, 1 full frame) drops the
  tracked-actor crop while dialogue is open and evaluates the whole view. It needs **Limit to
  Tracked Actor** on. Without an override the crop is untouched: in dialogue the tracked
  actor is normally the speaker, so the crop keeps following it.

History is reset once when a frame leaves a suspension and when it enters a situation whose
scope or crop differs from the previous one, so NR never blends across them.

Both VR and SE/AE use this hook. In VR there are two persistent Feature 18
instances; in flatrim only eye zero is evaluated. Color and depth/motion guides
use the current render-eye dimensions. Changing dimensions, format, eye count,
or explicitly recreating resources recreates the NR instances.

### Tracked-actor crop

**Limit to Tracked Actor** (`Upscaling.neuralRenderingTuning.regionOfInterest`,
default off) restricts evaluation to a crop around the most prominent actor the
camera can see and leaves the rest of the frame at pre-NR content. It is not an
NGX parameter: it sets the Color/Output subrects and gates the composite mask in
`ColorTransferCS.hlsl`, so the periphery never samples the undefined region
outside the evaluated subrect.

The main thread scores every loaded actor within `kMaxActorDistance` by its
on-screen coverage, falling off with distance from the frame centre by a
Gaussian (`kCentralitySigma`), and adds a sticky bonus (`kIncumbentScoreBonus`)
to the actor the crop already follows, so two similarly sized actors do not
alternate and reset NR's history. A candidate covering less than
`kMinVisibleAreaFraction` of an eye is dropped, and a candidate no eye sees is
not a candidate at all. The player is a candidate only in third person on
non-VR runtimes; in first person and in VR it sits at the camera, and a crop
around it would be the near plane. The candidates are sorted by score and projected per eye
in that order, so the line-of-sight rays only run on the best few; the winner's
per-eye pixel crop goes through the stabiliser before publication. The crop
maths, the stabiliser and the reset rules are shared in `Util::Region`
(`src/Utils/Region.h`); this actor source's own values (tracking distance,
minimum visible fraction, centre falloff, incumbent bonus, padding, stabiliser
thresholds, reset policy and history tolerance) are named constants in
`src/Features/Upscaling/NeuralRendering/ActorRegion.h`. A second region source,
such as a gaze-driven one, adds a sibling namespace with its own
values rather than a new mechanism. With the toggle off, or with no actor
tracked, the crop is the whole frame and NR evaluates exactly as it does
without it.

A crop that moves keeps NR's temporal history. NR's history lives in crop-local coordinates, so each eye's motion
vectors get the crop origin's move since the model last ran added to them (`MotionOffsetCS.hlsl`, applied to a
private copy so the gain reuse still reads the game's motion). The history resets only when the crop appears or
disappears, resizes by more than one alignment step, or jumps by more than half its extent. Side-by-side
evaluation keeps the reset-on-move rule.

The crop controls below only act through a tracked crop, so they follow that
toggle: **Show Region Overlay**, **Crop Fit** and **Track Multiple Characters**
are greyed out while it is off, and `NR::Tuning::Sanitize()` clears all three
(`regionFit` back to Padded) whenever `regionOfInterest` is off, so a value
loaded from a config file cannot read as active while the pass ignores it.

The bound the crop projects is the actor's authored local-space box
(`GetBoundMin`/`GetBoundMax`) carried into world space by its own root transform,
not the engine's world-bound sphere: a sphere's cube is about its radius on every
side whatever the actor's shape, so a standing humanoid got a box as wide as it
is tall. An unusable authored box (a non-finite component, or an inverted axis)
falls back to the sphere-cube.

That box is the rest pose, so a swung limb or a ragdoll leaves it. For the actors
that reach the crop (not for the per-frame ranking of every actor) the bound also
includes the box around the skeleton's joint positions, grown by `kJointMargin` for
limb thickness, so the crop follows the pose. A dead or ragdolled actor keeps an upright
root while its bones lie flat, so its bound is the joint box alone. Camera nodes and any node further than
the body's own reach from its rest-pose box are ignored, and the walk visits at most
512 nodes. `Util::GetActorBoundPoints` in `src/Utils/ActorUtils.h` builds the points
and `Util::IsActorVisibleFromEye` does the line-of-sight test, so the engine access
lives in one utility and the NR code only projects points.

**Show Region Overlay** (`Upscaling.neuralRenderingTuning.regionOverlay`,
default off) draws the crop for debugging: a green outline in the game frame,
through the composite kernel of `ColorTransferCS.hlsl`, and the same per-eye
rectangles over an NR-resolution preview at the bottom of the Neural Rendering
tab. Inside the green outline it draws the tracked actor's own projected box as
a second, thinner yellow outline, so the margin the crop adds around the
character is visible; that box is the raw pick and is not stabilised, so a box
that flaps is shown flapping. It is meaningful only with **Limit to Tracked
Actor** on; it draws nothing while no actor is tracked, and an outline along the
frame edge when a tracked actor's crop fills the whole frame. The per-eye crop is
also readable without the overlay from `openshaders.feature diagnostics`
(`neuralRegionActive` and `neuralRegion`), which reports each eye's rect in
pixels.

In developer mode only, a **Crop Fit** control selects how the crop is fit to the
projected bound: **Padded** is the normal padded crop, and **Tight** evaluates the
grid-aligned bounds alone with no margin, for checking what the crop covers on its
own. Both keep the 64 px alignment and the stabiliser, since NGX must not be handed
an arbitrary subrect.

**Evaluate Eyes in Parallel** (`parallelEyes`, VR only, on by default) records the
second eye's evaluation on a second compute queue (`NeuralRendering::ParallelQueue`). NR's
model kernels launch few thread blocks, so the two eyes' runs overlap there; a second direct
queue does not overlap. The main queue waits for the second queue before the D3D11 output
dependency, so the composite sees both eyes. If the queue cannot be created, or an evaluate
fails while the second queue was in use, it falls back to one queue for the rest of the
session and logs a warning.

Also in developer mode, **Track Multiple Characters** (`regionGroup`) grows the crop
to cover the next most prominent actors, in score order, while the union stays under a
share of the eye (`GroupAreaCap`: `kMaxGroupAreaFraction` by default, or the
calibrated cost knee once a calibration has run), with at most `kMaxGroupActors`
members and `kMaxGroupCandidatesTested` line-of-sight tests per frame. An actor that
one eye cannot see does not stop the other eye's crop from growing. The yellow box is
then the union of the members' boxes, and the tracked actor that carries the
incumbent bonus stays the highest-scoring one.

**Calibrate Crop Cost** (developer mode; DevBench action `calibrateNeuralCrop`)
forces centred crops of shrinking area (`CropCalibration::kFractions`, the full
frame first) for about half a minute, times `Upscaling::NREvaluate` from the
profiler over four passes, and reports the fastest low-percentile GPU time per step
(NR's timing flips between a fast and a slow state, so a median would be arbitrary),
`stabilityRatio` between passes, the cheapest step and the
largest crop within `kKneeTolerance` of it under `neuralCalibration` in the
diagnostics. It refuses to run with frame generation on, since frame generation
paces the frame and skews the GPU zones, and it fails while the model runs below
the eye size, since the forced crop cannot reach it.

Inside the crop the neural result eases in with a smoothstep ramp, so the different
shading NR gives the crop does not end at a hard seam. The band on each side spans the
margin between the tracked actor's box and the crop edge, kept between 16 and 96 px
(`RegionFeather` in `package/Shaders/Common/RegionFeather.hlsli`), so the weight reaches
1 by the actor's outline and the whole margin is used for the transition. With no actor
box, as in the calibration sweep, the band is 32 px, and an edge on the frame edge has no
band. The crop's minimum padding (`kPadding`) is what leaves that margin.

Both drawings come from reusable helpers: `RegionOverlay::OutlineOnly` in
`package/Shaders/Common/RegionOverlay.hlsli` composites a region outline over a
pass's own colour without changing anything else in the frame, and
`Util::RegionOverlay::Draw` (`src/Utils/RegionOverlay.h`) outlines pixel rects over
an already-drawn ImGui image, so another feature can show a rectangular region
with neither a new HLSL helper nor a new rect type.

The published crop is always stabilised, which is what keeps a crop that jitters
by a grid step every frame from resetting NR's temporal history continuously.
`Util::Region::RegionStabilizer` holds the crop for `kStabilizerPolicy.holdFrames`
after the candidate goes inactive, keeps it unchanged while the candidate stays
inside it, grows it only by union, and shrinks it only once a whole
`kStabilizerPolicy.shrinkWindowFrames` window's envelope is at most
`kStabilizerPolicy.shrinkAreaFraction` of the held area. A crop change larger
than one alignment step, or an appearance or disappearance, adds `RegionChanged`
to the frame's reset reasons; the camera, frame-gap and resource resets are
unaffected.

`openshaders.feature diagnostics` reports the crop and its cost:
`neuralRegionActive`, `neuralRegion` (one `{x,y,width,height}` rect per eye, in
the pixels of `neuralRenderSize`'s `{width,height,eyes}`), `neuralActorBounds`
(the tracked actor's own projected box, unpadded and unstabilised, in the same
per-eye shape), `neuralRegionSource` (which sources chose the crop:
`none`, `actor`, `fovea` or `both`), `neuralCalibration` (`state`, `fractions`, `stepMs`, `stabilityRatio`, `floorMs` and
`kneeFraction` of the last crop cost sweep), `neuralFrames`
(frames NR has applied), `neuralResets` (a cumulative count per reset reason,
keyed `request`, `first`, `gap`, `position`, `direction`, `projection`,
`creation`, `region`) and `neuralResetDrainMs` (cumulative CPU time blocked in
the history-reset drain). The counters are monotonic since NR started, so a
caller differences two reads: a `region` count that keeps rising against a
rising `neuralFrames` means the crop keeps moving, and a large
`neuralResetDrainMs` per frame means those resets are costing real CPU time.

### Fovea crop

Both crop sources are ignored while **Model Scale** is below 1 without peripheral
compression, because the model then runs on the whole reduced frame.

**Follow Foveation** (`Upscaling.neuralRenderingTuning.regionFollowFoveation`,
default on) is the second region source. On VR, while FoveatedRender is active
(DLSS or FSR selected and the region narrower than Full Eye), NR evaluates only
the foveated region, so the periphery keeps its pre-NR content, which the
foveated route replaces with its cheap stretched view anyway. It does not act
through the tracked actor: the foveation region alone is a valid crop, so the
control stays set and usable with **Limit to Tracked Actor** off, and
`NR::Tuning::Sanitize()` does not clear it. With a tracked crop the two are
intersected per eye (`Util::Region::ClipRegion`), so the clip never leaves NR
evaluating outside the region the upscaler sharpens.

The per-eye UVs come from `FoveatedRender::GetClipUV`, which reports nothing
while foveation is inactive or the user is dragging the region; skipping the
clip for those frames costs at most the resets of leaving and re-entering it,
not one per drag frame. `NR::FoveaClip::BuildClip` (`NeuralRendering/
FoveaClip.h`) turns the two UVs into a per-eye pixel clip, padded by the
shader's 32 px default feather band and aligned to the usual 64 px grid, so the
composite's fade to pre-NR content lands in the stretched periphery instead of
the sharp region; it is inactive unless both eyes resolve.
`NR::FoveaClip::ClipSubject` narrows the yellow actor box the same way, dropping
an eye whose box falls outside the clip, so the overlay and the feather subject
never extend past the evaluated crop and an out-of-region actor leaves the
feather band at its 32 px default. The clip is skipped while the crop cost
calibration forces its own centred crops and in the main and loading menus, the
same gate the foveated route uses. `neuralRegion` and `neuralActorBounds`
describe the tracked-actor source alone; `neuralRegionSource` reports whether
the fovea clip also narrowed the crop the last frame evaluated.

## Resource and temporal contract

- Color: a bounded display-referred proxy in an RGBA16 float carrier at
  render-eye resolution. The original scene-linear `kMAIN` RGB and alpha are
  retained separately for luminance-ratio writeback.
- Depth: the existing upscaling encoder reads the engine depth SRV,
  including VR's R24 depth view, and writes the device depth to R32 float
  unchanged: inverted (1 is near) when Reverse Z is active. Depth is not
  linearized.
- Motion: the same encoder's undilated path writes RG16 float, preserving
  correspondence with the center-pixel depth guide. The default Feature 18
  contract converts normalized eye-UV displacement to NR input pixels using
  the input width and height independently as motion-vector scales. The
  developer A/B switch can instead send identity scales. Reset frames submit
  zero motion because their previous history is invalid.
- Frame data: diagnostics observe cached camera position, view direction, and
  projection changes. These inferred cuts do not reset production history.
  Production evaluation does not supply camera aliases to Feature 18. When
  the developer **Feed historical camera parameters** option is enabled, the
  current jitter, frame time, world-to-view matrix, and view-to-clip matrix
  are supplied for the diagnostic comparison. Before a history reset, prior
  NR GPU work is retired. Frames retaining history keep GPU-only interop
  ordering.
- Loading transitions, skipped world frames, enable changes, shader
  invalidation, and resource recreation invalidate history. Ordinary UI menus
  continue evaluating NR when the world rendered that frame; UI composition
  remains later in the frame and is not passed through Feature 18.
  Resolution, format, eye-count changes, or explicit resource recreation retire
  GPU work and recreate the eye resources and NGX instances together. Changing
  only the engine texture pointer does not recreate NR.

The runtime receives independent depth and motion subrects and X/Y motion scales
from the producer. It clamps each subrect against its own D3D12 allocation before
writing the Feature 18 parameters; an empty region fails evaluation. This follows
the resource-metadata handling in [OptiScaler DLSSNR PR #42](https://github.com/Dagherbou/OptiScaler_DLSSNR/pull/42).
That integration uses the game's SR `MVLowRes` flag to select render- versus
output-resolution motion. OS owns its guide encoder instead: it always extracts
the active render-resolution region, including the eye offset, into a separate
texture starting at `(0, 0)`. Its NR metadata therefore describes that extracted
texture, not the original packed engine allocation or the subsequent SR output.
No SR creation flags are copied into the Feature 18 creation flags.

For the current pre-SR path, NR input, depth, and motion extents are equal, so
making this metadata explicit does not change the normal values sent to NGX.
The OptiScaler fix alone does not establish the cause of OS's reported flicker.

The Feature 18 parameter contract and HDR behavior were checked against the
[DLSS5VKLayer contract notes](https://github.com/bmitch87/DLSS5VKLayer/blob/main/extracted_pipeline_notes.md)
and its current implementation. Feature 18 uses a private runtime interface;
the version gate bounds this implementation to its observed ABI.

## Current Feature 18 contract

The runtime creates one persistent Feature 18 instance per rendered eye using
the observed 310.8.x D3D12 interface. It creates a same-resolution pass with
`DLSSNR.Width`, `DLSSNR.Height`, `DLSSNR.ScalingRatio=1.0f`, and
`DLSSNR.Hint.Render.Preset`. Parameters are
populated through `NVSDK_NGX_D3D12_PopulateParameters_Impl` before creation.
The creation contract also supplies `DLSSNR.ControlMask=nullptr`,
`DLSSNR.UseAutoMask`, and `DLSSNR.UICorrection=1u`.

Unbounded scene-linear values are not sent to Feature 18. The input is the bounded
display-referred proxy described below. The original scene-linear frame remains
separate and is used for reconstruction after model evaluation. This D3D12 interface
is observed rather than officially documented; successful creation and evaluation do
not by themselves establish image quality or temporal correctness.

`DLSSNR.DepthInverted` follows the Reverse Z-Buffer feature, which is restart-gated, so
the depth guide's convention never changes while the game runs. Frame time and jitter
reach Feature 18 sanitized: a non-finite or negative frame time reads as zero and a hitch
is capped at 250 ms, and a non-finite jitter offset or one beyond a pixel reads as zero.

Feature resources and frame parameters are updated in place after creation.
Appearance tuning is written before creation, and committed UI tuning changes
recreate the persistent eye handles, as does a settings load, DevBench set or
restore of defaults that changes one of those values. A contract change must
likewise retire queued GPU work before releasing the handles and recreate both
eye instances when it changes creation-latched parameters.

Unsigned, float and resource parameters are written through the public
`NVSDK_NGX_Parameter::Set` overloads. The runtime sets only parameter names the
`nvngx_dlssnr.dll` builds contain as strings; a name they do not contain is not written.

After each creation the runtime reads `DLSSNR.Available`, `DLSSNR.NeedsUpdatedDriver`,
`DLSSNR.MinDriverVersionMajor` and `Minor`, and calls the `DLSSNRGetStatsCallback` the
parameter block registers, which reports the model allocation, the optimization level and
whether the snippet is a development branch. `Available` and `NeedsUpdatedDriver` are
recorded as present or absent, because the populated block may not carry them; the driver
version, optimization level and branch flag are reported as null when the runtime does not
answer them. A recreation of the model refreshes the snapshot. The values
appear in the settings panel and in the `capability` object of `neuralRenderingStatus`; none
of them gates the pass.

The public [DLSS5VKLayer creation code](https://github.com/bmitch87/DLSS5VKLayer/blob/main/core/ngx_snippet.cpp#L509-L523)
and [HDR input description](https://github.com/bmitch87/DLSS5VKLayer#hdr-input)
are reference evidence for the selector names and values. They do not establish
the complete D3D12 private ABI. Independent projects such as
[video2dlssnr](https://github.com/DaniilSokolyuk/video2dlssnr#neural-rendering)
and [DLSSNR-Cost-Scaler](https://github.com/xenmods/DLSSNR-Cost-Scaler) likewise
provide observed pre-release behavior rather than an official Feature 18 guide.

`ColorTransferCS.hlsl` now keeps the scene-linear frame in `Original` and builds
a separate bounded proxy for Feature 18. It applies the current exposure, a
luminance-preserving soft knee above display white, a hue-preserving peak bound,
and the existing linear-to-sRGB conversion. Feature 18 therefore sees an opaque
display-referred image in the 0–1 range.

When Post Processing is active, the host derives the scene white point from its
latest GPU adaptation value, exposure compensation, adaptation limits, and enabled
color-grading exposure multiplier. The input is divided by that white point and
writeback multiplies by the exact saved value. This matches the float-HDR reference
contract without a tone curve, ceiling, or CPU readback. The scalar is one when
that exposure pipeline is unavailable. Feature 18 still owns its internal temporal
auto-exposure state.

NR output is decoded only into the same proxy space. A luminance ratio with a
near-black floor and two-sided highlight bounds is applied to the untouched
scene-linear RGB. The model cannot replace the frame's hue or alpha, and its
bounded proxy is never inverse-tone-mapped. Both eyes must evaluate successfully
before either is written back. NR remains before the existing HDR DLSS pass and
the actual tone mapper stays downstream. Per-eye history/reset behavior is unchanged.

Runtime validation still requires the supported hardware and in-game comparison in
SE/AE and VR. A C++ build and deployment do not establish native HDR model support,
image quality, or temporal stability in this D3D12 path.

## Applying Neural Rendering by material

**Apply Neural Rendering To** is one checkbox per material (Skin, Hair, Eyes, Foliage,
Landscape, Cloth Gear, Metal Gear and Everything Else) with Select All, Select None and Characters Only quick
buttons. A checked box is strength 1 and an unchecked one is 0; a partial strength set in
**Fine-Tune Strengths** counts as checked. All materials at full strength, the default, is
the unfiltered frame and leaves the by-material path off. The by-material path is backed by
`neuralRenderingTuning.materialStrength`, the eight strengths (`strengthSkin`,
`strengthHair`, `strengthEyes`, `strengthFoliage`, `strengthLandscape`, `strengthCloth`,
`strengthMetal` and `strengthOther`, each 0 to 1 where 1 applies NR fully and 0 bypasses it) and `strengthEdgeSoftness` (0 to 4 pixels), binds
Feature 18's graded `DLSSNR.ControlMask` lane. The mask is `RGBA8_UNORM`:
`(strength, 1, structure, 1)`. R scales the blend (`out = input + R * (NR - input)`),
G scales the tone edit and stays 1, B scales the model's structure edit and takes the
per-material structure strength (`structureSkin`, `structureHair`, `structureEyes`,
`structureFoliage`, `structureLandscape`, `structureCloth`, `structureMetal` and
`structureOther`, each 0 to 1, default 1, full model size only), and A is unused and
stays 1. Binding any control mask replaces NR's automatic mask; a 1.0 mask equals no
mask. `strengthEdgeSoftness` averages each material's values over a `(2r+1)`-square
box, clamped at the eye bounds, so a material boundary is soft rather than hard. With
by-material off and no structure edit set, nothing is bound and the shipped null-mask
path is emitted exactly as before.

`CategoryMaskCS.hlsl` rebuilds one `RGBA8_UNORM` control mask per eye every frame,
sized to the Feature 18 **output** extent, from the `Masks2` SRV at the same per-eye
pixel offset `ColorTransferCS.hlsl` uses (`id.xy + EyeOffsetX`), writing
`(strength, 1, structure, 1)`. `DLSSNR.UIAlpha` and `DLSSNR.Backbuffer` stay on the
shipped null path because binding a control mask and `UIAlpha` together can collapse
the network contribution; `UseAutoMask` keeps its tuning value. The four
`DLSSNR.ControlMaskSubrect*` keys are written equal to the output subrect at both
creation and evaluation, so an active crop does not move the mask: the mask is indexed
by the same absolute eye pixel as the NR input, and only the subrect the runtime reads
it through changes.

This is a quality control, not a performance one: `NREvaluate` still runs over the
whole frame at a fixed cost, so masking a material does not save GPU time.

Feature 18 latches the `ControlMask` binding at creation, so switching `materialStrength`
or a structure edit on or off recreates the persistent eye features at the single
per-frame detection point in `DrawBeforeUpscaling`, which also covers a devbench change;
a strength, structure or softness change only rewrites the per-frame mask, with no
rebuild and no history reset. If the deferred material lane is absent or the mask shader
or texture cannot be created, the pass logs once and falls back to the shipped
unprotected path for the session; an NGX or SEH fault with the mask bound turns the
setting off for the session without changing the saved value. Both are reported by
`materialStrengthAvailable` on the `neuralRenderingStatus` query.

Test it through devbench: `openshaders.feature set shortName=Upscaling
settings={"neuralRenderingTuning":{"materialStrength":true,"strengthSkin":0,...}}`,
then read `materialStrengthAvailable`, `materialStrengthActive`,
`materialStrengthValues` (None, Skin, Hair, Eyes, Foliage, Landscape, Cloth, Metal),
`materialStructureValues` (the same order) and
`materialEdgeSoftness` from `neuralRenderingStatus`, and capture a frame with
`captureNeuralRendering`.

**Cloth Gear and Metal Gear** are the actor-attached draws (the engine's character-light
flag on the Lighting permutation) that are not skin, hair or eyes. The Envmap technique is
Metal Gear and every other technique is Cloth Gear. This follows the shader technique, not
the material, so a non-envmapped helmet or cuirass reads as Cloth Gear, and the mouth and
creature bodies do too; held and sheathed weapons are Envmap and read as Metal Gear. Both
are at full strength by default, and Characters Only leaves them off.

### Show material map

**Show Material Map** (`Upscaling.neuralRenderingTuning.showMaterialMap`, default off) is a
debug view that draws the deferred material lane instead of the composited image, so the
pixels each material covers can be checked on a real character. It adds no pass: the
existing composite kernel of `ColorTransferCS.hlsl` decodes the same `Masks2` SRV
`CategoryMaskCS.hlsl` does and reads a few more cbuffer values, so the setting costs no GPU
time.

Every pixel whose decoded category is enabled in `materialMapFilter` is drawn; a pixel of a
disabled category keeps the normal image. The filter is a bitmask with one bit per
`NeuralRenderingCategory` id (bit 0 None, shown in the panel as **Everything Else**, then bit
1 Skin, 2 Hair, 3 Eyes, 4 Foliage, 5 Landscape, 6 Cloth and 7 Metal), all eight on by default.
`NR::Tuning::Sanitize()` keeps only the low eight bits, so a hand-edited config cannot select a
category that does not exist.

`materialMapMode` picks what a drawn pixel shows. **Category colours** blends the pixel's
fixed `DebugColor` over the composited image at 0.65 opacity; these are the colours the
developer **Debug view** combo's Category entry draws, and the panel shows them as legend
swatches beside the filter. **Strength** replaces the pixel with a colour ramp of the
strength the by-material path gives it (purple at 0, then blue, green and yellow, to red
at 1, with a legend bar in the panel), so a material the classification mislabels reads as
the wrong strength and full strength is not mistaken for an absent lane. The strength view samples the
pixel's own label and skips the `strengthEdgeSoftness` box average, which approximates the
mask `CategoryMaskCS.hlsl` builds; with every material selected nothing is protected,
so it shows full strength (red) everywhere.

DevBench sets the three keys under `settings.neuralRenderingTuning` and reads
`showMaterialMap` back from `neuralRenderingStatus`.
`showMaterialMap` is not carried across launches: the launch resets it to off, so
a saved debug tint cannot colour characters later. **Include Nearby Characters** sits beside
**Limit to Tracked Actor**, since both set how much of the frame Neural Rendering evaluates. The
developer-mode controls (the NGX automatic-mask toggle, crop fit, the crop-cost sweep, and the
isolation tests, guide-mask toggles and debug views) sit under the panel's **Developer** node.

## Feature 18 output channel-order test

Feature 18 runtime builds do not consistently expose the channels of an
`R16G16B16A16_FLOAT` output as RGBA. This behavior is independently handled by
[ComfyUI-DLSS5-NR](https://github.com/lisitskyaa/ComfyUI-DLSS5-NR/blob/main/nodes.py),
which documents wrong or blue colors and swaps returned slots `[2, 1, 0]` for
BGRA-like builds, and
[obs-dlss5-nr](https://github.com/Saganaki22/obs-dlss5-nr/blob/master/src/bridge/nr_bridge.cpp),
which packs the input as RGBA16F and compares RGBA and BGRA interpretations of
the returned output.

The Skyrim test of the 310.8 DVS Production runtime, SHA-256
`8270B350CD82DE5CE89806872CDD6B6A9249B80836B91BBEB3573470744CC206`,
disproved BGRA output for this build. Changing
`NeuralOutput[id.xy].rgb` to `.bgr` produced an immediate full-frame blue cast,
including the original scene rather than only NR-generated highlights. This is
the expected signature of swapping an already-correct RGBA result. Open Shaders
must retain `.rgb` for this runtime. Its earlier localized blue lighting and
colored highlight blocks have a different cause.

The test also establishes that the input must remain RGBA. Runtime-specific
channel selection may be useful for other DLL builds, but it must not be inferred
from the 310.8 version number alone.

Because the channel order belongs to the build and not the version number,
`Runtime::Initialize` accepts only the builds listed in
`NR::kValidatedRuntimeSha256`: the 310.8 DVS Production runtime above and the
310.8.0.0 test build, SHA-256
`E16BCF15E16E13F527491CDF7845B2FE6521A738D8F7C9C721866A8496E1FC8E`, whose
in-game SE/VR captures showed no channel swap. Any other 310.8.x build is refused
with a latched failure instead of being rendered through an unverified channel map,
unless developer mode forces it through for evaluation as described under
[Enable](#enable).

### 310.9 runtimes

The NVIDIA-signed 310.9.16.0 `nvngx_dlssnr.dll` (SHA-256
`2BC19BC09A7B89DD44F73E2AC0108FCC586E2154BDD0830F242F4F040E28789F`) is pinned in
`NR::kValidatedRuntimeSha256`, and so is the
[openNR](https://github.com/clshortfuse/openNR) `compat-fp16-310.9.16` rebuild of it (SHA-256
`CDFA6C1EC784867182164C7836F324F087B5C9F374D0C9FE46F54999FEABF3ED`, the profile's reference output,
also distributed as `nvngx_dlssnr_compat-fp16-310.9.16-cuda13.4.3`). That build is unsigned; it keeps
NVIDIA's RTX 50 kernels and weights and adds the FP16 kernels RTX 20, 30 and 40 cards need, which the
NVIDIA build lacks. Its in-game check ran on an RTX 5090, which uses those RTX 50 kernels, so the
channel order of its RTX 20 to 40 kernels is not verified here. Any other 310.9.x build is accepted by version only, so it loads in
developer mode or with **Use This Build Anyway**.

No build is preferred automatically: the pass loads the one selected under **Runtime Build**, by default
the file directly in the Streamline folder. On RTX 50 cards prefer the NVIDIA-signed build; on RTX 20
to 40 cards use the compat build.

The runtime ships two networks chosen at feature creation by `DLSSNR.Hint.Render.Preset`.
`Tuning::modelPreset` writes 1 (the original 310.8 network, the default) or 2 (the newest, faster one), and
changing it recreates the eye features. A 310.8 runtime always gets 0.

Measured in game on VR (1080x1200 per eye, RTX 5090, Dragonsreach hall, scene frozen, eye-staggered
captures of the model input and output):

| Network                      | `NREvaluate` GPU, median | Mean model gain | p99 gain |
| ---------------------------- | ------------------------ | --------------- | -------- |
| 310.8.0.0 runtime            | not timed                | 0.236 stops     | 1.11     |
| 310.9.16 original (preset 1) | about 4.5 ms             | 0.236 stops     | 1.12     |
| 310.9.16 newest (preset 2)   | about 2.6 ms             | 0.167 stops     | 0.76     |

The original preset reproduces the 310.8 gain: the maps differ by 0.039 stops, the same as two captures of
one network. The newest network applies a weaker, finer-grained gain (the maps differ from the original's by
0.16 stops). The red, green and blue gains are the same across all three, so there is no channel swap. The
scene had no characters, so skin, hair and eyes were not compared.

#### Choosing a runtime build

The default runtime is the `nvngx_dlssnr.dll` in the Streamline folder. Other builds can sit beside it, each
in its own subfolder with the same file name (for example `Streamline/310.8/nvngx_dlssnr.dll`). When any
exist, the panel shows a **Runtime Build** combo and `Tuning::runtimeVariant` names the subfolder; empty is
the default file. Each build is classified on its own (version, SHA-256, validated or not), so an
unvalidated one still needs developer mode or **Use This Build Anyway**. Changing the choice drains the GPU,
unloads the running runtime and loads the other one, the same rebuild a retry performs. A choice made
while NR is off, suspended or waiting for a world takes effect on the next frame that can run it. The
picker lists each build with its version and verdict, and the Upscaling debug page shows the same table
under the Streamline DLL list. The devbench status reports `runtimeVariant` and `runtimeBuilds`.

The existing scene-white normalization is separate and remains valid. Open
Shaders' exposed-linear value `1.0` represents the current scene paper white,
matching the documented float-HDR convention. Applying another paper-white
multiplier would double-scale the image and would not fix red/blue inversion.

## Color boundary and reconstruction

Public D3D12 implementations consistently bound the image presented to Feature
18 to a display-referred range. Open Shaders follows that resource-value rule
while retaining an RGBA16F carrier: `ColorTransferCS.hlsl` derives a bounded
proxy from the scene, and Feature 18 receives that proxy at render-eye
resolution. The HDR selectors in the private creation contract describe the
model route; they do not authorize passing unbounded scene-linear values to the
model.

The implementation avoids the earlier unbounded form
`max(ToLinear(kMAIN), 0) * exposure`. Exposure and the current scene white point
are applied while building the proxy, then a soft knee and peak bound keep the
model input in display-referred range. The original scene-linear RGB and alpha
remain untouched for reconstruction. This separation is required because the
public D3D12 evidence does not establish an unbounded scene-linear Feature 18
contract.

Feature 18 output is decoded in the same proxy space. Open Shaders derives a
luminance/detail ratio between the NR result and the original proxy, bounds that
ratio around invalid or near-black pixels, and applies it to the untouched
scene-linear HDR color. The model cannot replace the frame's hue or alpha, its
output is never inverse-tone-mapped, and the existing downstream tone mapper
remains the only tone mapper whose result reaches the display. This keeps NR
before DLSS for performance while preserving the scene's HDR highlight energy.

## Ownership and synchronization

The host tone filter separates the current NR/input log-luminance difference
into low and high spatial bands. Equal band strengths use the unfiltered
difference directly. Unequal strengths, or a band diagnostic view, prepare a
per-eye `R32G32_FLOAT` texture containing input log luminance and the difference
once per pixel. The 5-by-5 filter reads that texture instead of decoding both
proxy images for each neighbor. This scratch texture carries no frame history;
Feature 18 still evaluates once per eye.

`D3D12Interop` obtains the renderer adapter via `IDXGIDevice::GetAdapter`,
creates a D3D12 direct queue, and opens D3D11-created NT shared textures.
It reuses OS `Texture2D`, `ConstantBuffer`, `LazyShader`, resource naming,
and the existing `EncodeTexturesCS` shader.
The encoder's mask outputs at `u0` and `u1` have full-eye R8 UNORM scratch
UAVs, reused sequentially across eyes; motion and depth occupy `u2` and `u3`.

The shared fence orders D3D11 input writes, D3D12 evaluation, and D3D11
output copies. D3D11 flush submits the input signal without waiting on
the CPU. Shared resources transition from COMMON to shader reads/UAV and
back to COMMON before D3D11 consumes them. Three command allocators are
reused only after their completion values retire. CPU waits occur for
allocator backpressure, history resets, recreation, and teardown. Changing
the historical-camera diagnostic option also drains the queue before releasing
the existing Feature 18 handles. Both eyes must succeed before either result
is copied back. D3D11 pipeline state is restored on all exit paths.

`Runtime` caches the NR and NGX core exports at initialization. Handles,
parameter objects, loaded modules, and COM resources have RAII owners.
The NR-only IAT hook is installed once, uses a thread-local scope around
NGX calls, and restores the original import when the runtime is destroyed.
It does not patch Skyrim or the existing Streamline imports.
Its synthetic `nvngx.dll` caller-path string is solely a compatibility identity;
it is not a dependency and no physical `nvngx.dll` is required in the runtime
directory. Initialization commits ownership only after parameter allocation
completes. Any earlier failure releases allocated parameters, shuts down a
successfully initialized NGX session, restores the IAT, and unloads the modules.

## Eye-staggered reuse

VR only, off by default; the Performance profile turns it on. The stagger evaluates Feature 18
for one eye per frame (the even frames eye 0, the odd frames eye 1) and reuses
the other eye's gain, so a frame runs one model dispatch instead of two. That
is the whole point: the model is the pass's dominant cost, roughly 4.4-5.0 ms
of VR's 11.1 ms frame budget, and this halves it.

What is reused is only the model's brightness change, never its pixels. The
composite already treats the model as a per-pixel luminance gain on the
untouched HDR frame, so the store pass records exactly the log gain and the
input luminance the composite's own tone table is built from, and the reuse
pass reprojects that gain through the eye's motion vectors and rebuilds a proxy
whose luminance ratio is the same gain. Crop, material alpha, tone filtering,
category strengths and protection all still run, unchanged, for the reused eye;
only its colours come from its own frame.

The stored gain belongs to the last model frame, so a second reused frame in a
row has to reach back further than one frame of motion. Every reuse pass writes
the motion from its pixels to the stored gain, and the next one adds it, sampled
where this frame's motion lands, to its own. A model frame starts the chain
again.

The reprojected position takes four bilinear taps of the stored gain. A tap is
dropped, giving no gain rather than a stale one, when its depth differs by more
than `kReuseDepthTolerance` from the depth stored beside the gain, or when the
input luminance differs by more than `kReuseLumaTolerance` in log2, which is what
a light change or a flash looks like. The remaining taps keep their bilinear
weights, renormalised, and a sample whose taps all fail (or that reprojected off
screen) falls back to the other eye's gain and then to `kReuseFallbackStrength`
of the gain stored at the same pixel when its depth agrees. Both depths are read
as linear view-space distances through the engine's own projection terms, and the
guide's depth convention arrives as a runtime value, so a Reverse Z guide is
handled without a second shader permutation.

Anything that makes a stored gain unreprojectable evaluates both eyes for that
frame: a history reset of any kind, resource recreation, a change of the
evaluated crop, a material-lane or material-strength change, the dialogue
suspend/resume transition, a running crop calibration, a non-production colour
conversion, and the diagnostics that isolate history (bypass evaluation, copy
input to output, interop round trip, force reset, zero motion). Frame generation
switches the stagger off entirely while it is active, and logs that once.

An eye the model skipped runs again two frames after its last run, so it is
missing one frame of its own history. **Gap Handling** picks what it is told:
the default doubles that call's motion scale and frame time, so one frame of
motion covers both, and the other resets that eye's history instead.

The cost model is one model dispatch per frame plus two small compute passes,
against two model dispatches. Measured with Tracy on VR (Dragonsreach, frame
generation off), NR GPU time fell from 5.32 to 3.16 ms per frame, and the two
added passes cost 0.04 ms.

To measure the reuse error, run `captureNeuralRendering` with
`verifyReuse: true` while the stagger is active. That frame also runs the model
on the eye that would have reused, and writes `NR_verify_input`,
`NR_verify_model` and `NR_verify_reuse` for it, so the reused gain can be
compared with the model's own gain on the same frame. The next frame evaluates
normally.

## Verification boundary

Compile the universal `CommunityShaders` target with shader tests disabled.
Then compile the NR shaders for the working-tree diff:
`cmake --build <build-dir> --config Release --target validate_changed` (see
[Shader Development Workflow](shader-workflow.md#incremental-shader-validation)
for the target's prerequisites and config override; the target exists only
when the build is configured with `AUTO_PLUGIN_DEPLOYMENT` or `AIO_ZIP_TO_DIST`,
for example the `ALL-WITH-AUTO-DEPLOYMENT` preset). That step reaches
`ColorTransferCS.hlsl`, which the C++ build does not compile.

Runtime validation still requires the supported NVIDIA hardware/runtime and
manual testing in both VR and SE/AE: native and scaled rendering, eye
independence, toggling, loading, abrupt camera changes, and resolution
recreation. HLSL validation establishes only that the shaders compile: it does
not establish image quality, runtime compatibility, or GPU correctness, all of
which require the hardware run.

## Flicker diagnostics

Enable developer mode, then click **Run All NR Tests** in Upscaling's NR section,
close the menu, and reproduce the problem. The overlay labels eight tests of 600
world frames each:

1. Baseline.
2. Apply inferred camera-cut resets.
3. Apply inferred direction/projection resets while ignoring position.
4. Force a reset every frame.
5. Zero NR motion vectors (most useful while stationary).
6. Zero NR jitter parameters (the renderer's jitter remains active).
7. Serialize GPU execution using an explicit retirement wait; expect lower FPS.
8. Bypass NR output writeback while continuing NGX evaluation.

Repeat the same standing-still, turning, and walking pattern in each phase.
The sequence pauses when the OS menu is open, the world is inactive, NR is off,
or the game is paused. **Stop Tests and Restore** ends it early. Completion and
stopping restore the options selected before the sequence. Most diagnostic
changes apply live and reset history once. Changing **Feed historical camera
parameters** also recreates Feature 18 after retiring queued work. Loading,
frame-gap and resource resets remain active when inferred camera-cut resets are
disabled.

All diagnostic switches can also be changed manually during the same game session.
They are session-only, default off, and **Restore Diagnostic Defaults** clears
them. Toggling **Feed historical camera parameters** retires queued GPU work and
recreates the Feature 18 handles because it changes the frame-data contract.
**Copy Trace Path** copies the location of the suite's timestamped text file in
the Windows temporary directory. A game restart does not overwrite it. An
incomplete sequence still saves completed phases and periodically flushes its
current phase.

Each trace records options, scheduling, NGX results, detected and applied reset
bits, current/previous camera coordinates, engine previous camera coordinates,
inverse-view translation, position distance, direction dot product, projection
change, NR jitter and frame time per eye. The cut thresholds are distance >256,
direction dot <0.5 and projection change >0.1. Reset bits are 1=requested,
2=first frame, 4=frame gap, 8=camera position, 16=camera direction, 32=projection,
and 64=feature creation. Periodic summaries also use `[NRDiag/v2]` in
`OpenShaders.log`.

The overlay shows the last 120 engine frames, including missing hooks, and is
controlled by **Show NR Diagnostics** and the global overlay setting.
`COPY QUEUED` means the CPU submitted the output copy. These observations do not
validate GPU pixels or detect later writes to the same texture. The tests narrow
suspects; a visual difference is evidence to investigate, not proof of a fix.
