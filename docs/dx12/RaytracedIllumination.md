# Raytraced Illumination

Select **Raytraced Illumination** in **DX12 Mode** and restart the game. Existing DX12 installations default to **RT Shadows**. The mode requires DXR 1.1 and the matching DXIL and shader sources. It keeps the raster renderer, PBR materials, effects, upscaling and presentation. NativeLLF replaces Light Limit Fix. The new mode also replaces Screen Space GI and Dynamic Cubemaps for the session, preserving their saved settings.

Once FXC compilation finishes at the main menu, **Compiling DX12 pipelines** shows progress for the selected mode. Completed pipelines are reused across cells. Loading a save early can still require preparation in the world. Scene geometry and lighting data are prepared separately.

With the DX12 runtime FSR upscaler active, **Upscaling** offers **FSR automatic exposure** (on by default). Turn it off to set **FSR manual exposure** from 0.125 to 8.0. A value of 1.0 is neutral. This control is independent of ray regeneration.

## Illumination controls

The **Illumination** tab has five sections. The four signals below start with quarter tracing on and checkerboarding off. Existing saved settings take precedence. Missing settings inherit the defaults below.

| Section             | Denoiser                 | Initial settings                                                                                                                                                                                                    |
| ------------------- | ------------------------ | ------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| Shadows             | Native visibility filter | Dominant light and stochastic sampling on, local radius 1.00 game unit, angular radius 0.27°                                                                                                                        |
| Global illumination | FSR Ray Regeneration     | Diffuse GI and offscreen GI on, strength 1.20, distance 8192 game units. Normal strength 16, radiance clipping 4 standard deviations                                                                                |
| Ambient occlusion   | Native universal         | Ray traced, radius 32 game units, strength 1.00. Screen-space AO uses four depth samples and adds four diagonal samples where it detects occlusion. The sampling radius follows the projected size of the AO radius |
| Reflections         | Native universal         | Opaque and water reflections on, glossiness 0.50, water strength 0.35                                                                                                                                               |

### Sampling and reconstruction

The shared camera pass traces one primary ray per internal render pixel before upscaling. The receiver depth, material guides and reconstructed lighting cover that same grid. Changing an individual trace setting changes only the secondary work. Compared with older all-quarter presets, this increases primary traversal and memory use. A quarter-resolution GI provider still processes its smaller input grid.

| Quarter trace | Checkerboard | Scheduled positions per signal                  |
| ------------- | ------------ | ----------------------------------------------- |
| Off           | Off          | Every pixel                                     |
| Off           | On           | Alternate pixels, exchanging parity each frame  |
| On            | Off          | One rotating position in each 2×2 block         |
| On            | On           | One rotating position in alternating 2×2 blocks |

For checkerboard reflections with quarter shadows and quarter GI, each complete 2×2 block reserves two positions for reflections and one each for shadows and GI. The positions rotate over four frames. With both switches on for one signal, it takes eight frames to visit all positions. Partial blocks at odd edges use the last valid row or column. A scheduled position can still skip work on a camera miss, a nonreflective material or a receiver with no relevant lights. Ray-traced AO shares the diffuse ray wherever the masks overlap.

Each signal has **Native reconstruction** settings. For GI select **Native universal** to edit them. AO uses them in **Ray traced** mode. **Spatial strength** controls how much nearby samples influence a traced pixel. Empty positions still need compatible neighbors. **Edge protection** reduces the contribution of samples that approach the depth or normal limits. The shadow pass uses depth and the sign of the receiver distance because material normals arrive later.

| Native signal | Spatial strength | Effective history (frames) | History weight | Relative depth tolerance | Minimum normal agreement |
| ------------- | ---------------- | -------------------------- | -------------- | ------------------------ | ------------------------ |
| Shadows       | 1.50             | 1                          | 0.15           | 0.006                    | —                        |
| GI            | 1.00             | 3                          | 0.50           | 0.015                    | 0.900                    |
| AO            | 1.00             | 1                          | 0.50           | 0.015                    | 0.900                    |
| Reflections   | 1.00             | 8                          | 0.80           | 0.015                    | 0.900                    |

Edge protection starts at 1.00. Setting the history weight or frame count to zero disables temporal reuse for that signal. At one frame, shadows, AO and reflections store the previous spatial result before blending. GI and longer histories use a running blend with the sample age capped at the selected count, up to eight frames. Camera cuts, scene changes and frame gaps invalidate history. Surfaces that move on their own, such as swinging arms, accept a depth change of up to 5% between frames. Rough reflections also blend samples with different hit distances. Older presets retain their existing fields.

Each traced signal also has a **Denoiser** choice. **Recurrent** is available for GI, ray-traced AO, reflections and, under **Smooth shadows**, traced interior shadows. It averages up to 32 frames for GI and AO and 16 for reflections, blurs the result twice along the surface and uses that clean picture as the history of the next frame. New pixels take more samples and lean on settled neighbors. The blur narrows as a pixel settles and where rays end close by, which keeps contact shadows. GI also compares new light with its history over tiles of 16 by 16 pixels, so a lamp that switches on or off shows sooner. Differences that random noise could explain do not count, and a tile remembers rare bright rays longer, so that their absence is not taken for a lamp going out. Each tile also keeps the mean direction its light comes from. The blur uses it to turn the light of a neighbor to the slope of the pixel, which keeps the relief of normal-mapped and parallax surfaces. Light from a ray more than 16 times brighter than its tile is averaged over the tiles around it for up to 64 frames and shaded by the same direction, because a dark pixel would otherwise show it as a dot. GI history is also kept short around anything that moves past, so bounced light does not trail behind a character. Reflection history follows the mirrored picture and gets shorter while that picture slides over its surface. Water keeps only 2 frames, because its waves move on their own. Recurrent has no sliders and falls back to Native when it is unavailable. **Soften isolated highlights into a glow** belongs to the native filter. For traced interior shadows, Recurrent uses fewer samples and one pass less than Native at the same quality. It keeps the light that moving objects block apart in the same way.

Only diffuse GI can use **FSR Ray Regeneration**. Expand its settings to override cross-bilateral normal strength, stability bias, maximum radiance, radiance clipping, Gaussian kernel relaxation or disocclusion threshold. Unchecked controls use the provider defaults. **Reset signal to FSR defaults** clears the GI overrides. GI falls back to Native if the provider is unavailable, rejects a setting, fails to process the signal or receives a grid below 64 pixels on either axis.

### Water and opaque reflections

**Trace water reflections** gives visible water priority over the submerged opaque surface for the specular ray. Water shares the reflections grid and denoiser. **Water reflection strength** starts at 0.35 and moves in 0.01 steps. At 0.00 the water reflection is disabled. At 1.00 the flat mirror replaces the diffuse water contribution. Local highlights, sunlight and fog still apply. The model uses procedural wave normals that flatten as the slider approaches 1.00.

The receiver checks up to eight nearby, nearly horizontal water surfaces as well as cell water levels. This covers raised pools and banks in dry cells. The local bounds refresh every 16 frames and on scene resets. Approximate bounds, unregistered surfaces and steep water can still give incorrect coverage. At shorelines, reconstruction can use nearby samples on the same plane when a coarse grid sample lands on an actor or a bank.

Raytraced Illumination uses the positions of up to eight nearby straight or curved ocean wave objects to lift the water surface. The renderer subdivides the water mesh and raises small patches inside those footprints. The displaced water keeps its usual material, reflections and refraction. The separate wave sheets, foam and spray are hidden. Wave amplitude controls the height, and setting **Water reflection strength** to 1.00 flattens the surface. The effect requires a matching water surface at the placement height.

**Reflection glossiness** affects opaque reflections. The default 0.50 preserves the material's gloss. Lower values widen the reflection lobe and higher values sharpen it. Opaque reflection strength is independent of water weight.

**Focus on glossy reflections** starts on. Weak, rough surfaces skip the reflection ray. The compositor checks the full-resolution material again so a neighboring polished surface cannot light a rejected pixel. Strong reflectors keep a wider range of gloss. Turning this option off restores the full material range. **Maximum surface roughness** still limits trace eligibility.

Dynamic workload budgeting uses pre-frame-generation timing to raise the minimum gloss for weak reflectors from 0.60 to at most 0.72 under load. The Dev tab shows the current threshold. This adjustment preserves saved settings, water and the trace grids. Native filters use diagonal neighbors at traced checkerboard positions and axial neighbors at holes, including on quarter-resolution grids.

The native filter limits isolated bright points on opaque surfaces automatically. Nearby misses and hits at a different distance can help identify a stray highlight without contributing color across a reflected edge. Strong reflectors have a higher brightness threshold. Narrow glossy lobes use less random spread. **Soften isolated highlights into a glow** starts off and applies stronger compression with a small colored glow when enabled. Both treatments leave mirrors and water alone.

### Fire

Raytraced Illumination renders supported campfires, braziers, torches and candles as world-space volumes. Each flame stays anchored to its fuel source as the camera moves. You can pause time and orbit a brazier to see the gaps between curls change and the logs hide parts of the flame.

A single instanced pass runs at the end of world rendering. Each camera ray enters the volume, accumulates light and opacity through a procedural 3D temperature field and stops at the nearer of the volume exit and the opaque scene surface. Nearby plumes use up to 56 samples per ray and candles use up to 20. Distant flames use fewer samples. The volume stays outside the DXR acceleration structure. Translucent objects that write no depth cannot block the fire.

Large flames move 1.85 times as fast as before and candles move 1.35 times as fast. Each flame has its own brightness pulse, with a gentler response for candles. The renderer matches flames drawn in the preceding world pass to nearby warm point lights. Those lights flicker on surrounding surfaces, first-person objects and secondary hits in global illumination and reflections. A stationary light keeps flickering when you turn away from the flame, as long as it stays in the scene. Shadow origins and gameplay light levels stay fixed. A fire without a matching light still flickers visibly but adds no light to its surroundings.

Wind bends the plume above the fuel. Rain shortens and cools it when **Wetness Effects** supplies a rain signal. Exterior weather applies across the cell, including under roofs. Interior flames ignore weather. Candles have a narrower, steadier profile. Fire brightness, tint and saturation controls still apply.

The renderer identifies supported stock and EmbersHD layers by texture, palette and mesh names. It groups nearby emitters and draws up to 128 distinct volumes per world pass. It keeps the original effect when a shader or depth buffer is unavailable, the source is unsupported or the batch is full. Smoke, sparks and spell effects keep their own materials.

### Direct light in interiors

**Trace direct light** traces lamps, incoming sunlight and glowing surfaces in interior cells. Shadow maps are not drawn there while a traced result is available, and return within four frames if tracing stops or fails. Outdoor cells keep shadow maps and the shadow mask.

The pass samples lamps in proportion to their unshadowed contribution and stores the share of lamp light (RGB) and sunlight (A) that arrives. Materials evaluate their own BRDF and multiply by it. Fog, particles, water, grass and the first-person view read the same ratio from three camera-centered 96³ grids with 8, 24 and 80 unit cells. Shadows on them are therefore coarser away from the camera.

Light that characters and other moving objects block is kept apart from the light of the still room. Every pixel tests its six strongest lamps, and one weighted draw from the others, against moving objects in each frame. The still room keeps up to 32 frames of history and the blocked light eight, so moving shadows leave no trail. For the sun, the share that moving objects cover is stored without the window bars, so the bars do not show inside their shadows. The grids still blend both.

| Control                                   | Default | Notes                                                                                            |
| ----------------------------------------- | ------- | ------------------------------------------------------------------------------------------------ |
| Lamp rays per pixel                       | 2       | 1 to 4                                                                                           |
| Lamp size, Size lamps by reach            | 8, on   | Emitter radius in game units. Inverse-square size affects only falloff                           |
| Coloured shadows                          | On      | Glass tints light and other blended surfaces dim it                                              |
| Glowing surfaces light the room, strength | On, 1   | Up to 64 emissive patches act as lamps. Patches beside a placed lamp are skipped                 |
| Contact shadows, length                   | On, 6   | Screen-space march for the first few units                                                       |
| Surface detail shadows                    | 1       | Normal-map self-shadowing. Height maps and TruePBR use their own                                 |
| Sun softness                              | 0.5°    | Angular diameter                                                                                 |
| Lamp fixture clearance                    | 32      | Upper limit for ignoring the mesh that holds a lamp. The amount used is measured per lamp        |
| All lamps cast shadows                    | On      | Off keeps shadows only for authored shadow casters                                               |
| Game ambient light                        | 0       | Share of the authored ambient and unshadowed directional light that remains. Requires diffuse GI |
| Smooth shadows                            | On      | Temporal and spatial filtering                                                                   |

Sunlight enters a room only through the windows Interior Sun knows, unless **Detect Physical Openings** is on. Then gaps in the walls admit it as well. Window masks from Interior Sun supply the window bars. Rules limited to named meshes do not apply because the ray scene stores no mesh name. Moving glass tints light like fixed glass, unless its material is animated or an actor wears it. Rigid moving objects that glow act as lamps. Glowing parts of actors light the room only through GI. A lamp placed inside solid geometry shines out through that one object if its surface is within 128 units.

The `status` query reports `directLighting.replacesShadowMaps`, `shadowMapDrawsSkipped` and `shadowMapDrawsExecuted`. The executed count stops rising in a settled interior.

### Direct shadows

**Trace dominant light** uses the exterior scene's directional light, including when there are no local lights. **Stochastic emitter sampling** samples across local emitters and the directional light's disk. The separate **Soft Shadows** controls apply only to standalone **RT Shadows**. Increasing either radius generally widens the corresponding penumbra.

The filter reconstructs local and directional visibility separately. Where local visibility changes across compatible receivers, it blends the same light's visibility at two traced positions. The second sample can contribute up to half the result. Moving receivers skip temporal reprojection. **Trace shadows at secondary hits** separately controls visibility tests when shading offscreen surfaces.

## Frame sequence

1. The shadow queue uploads changed light data and traces primary visibility. Static light guides are used where the sampling pattern permits them. The camera traversal supplies a signed distance to the shadow and indirect passes. Negative distances identify moving surfaces and zero marks a miss. Surface lighting rejects samples whose camera distance disagrees with the visible raster surface. Indirect light and reflections instead start from the drawn surface there, because traced characters can trail the drawn pose by a frame.
2. DX12 reconstructs the shadow mask before lighting consumes it. When directional visibility is unavailable the existing raster directional shadow remains in effect. Standalone **RT Shadows** retains its inline-query path.
3. The first visibility consumer waits on the shared shadow fence. With no direct shadows the wait moves to the deferred handoff. The deferred pass captures material, radiance and motion guides. A shared DXR dispatch traces GI, reflections and ray-traced AO. AO uses the GI ray at coincident samples and a short ray elsewhere.
4. DX12 reconstructs indirect lighting at render resolution. The composite reads resolved channels directly and gathers nearby samples only for missing channels. GI keeps its linear RGB color and multiplies by the receiving material. AO attenuates the ambient contribution while visibility masks handle direct lights. Forward water reads the specular result for its plane. Eyes and other surfaces drawn after the composite gather the diffuse GI of the opaque surfaces nearest to them.

Without shadow lights, active indirect rays still use the full camera grid. When only shadows need camera hits, the pass can skip exporting the receiver texture unless coverage diagnostics request it. Screen-space AO alone uses raster depth.

## Scene coverage and limits

When a reflected object has a geometry hit but no triangle shading data, the renderer uses its average material, emission and ambient lighting. Current-frame reuse checks the distance and plane of the visible surface. Only static receivers populate the persistent cache. Entries expire after 12 frames and require a matching one-unit cell and a compatible normal. Changes to static geometry or its alpha coverage invalidate the cache. Reconstruction history survives them and rejects mismatched depth and normals per pixel. Offscreen GI uses material averages. Reflections use 32 by 32 texture tiles, with averages for missing UVs or unavailable tile space. Fine details can disappear. Unsupported or unloaded geometry cannot contribute.

Camera, shadow, GI, AO and reflection rays include the same admitted solids. Terrain, streamed object and tree LOD, grass, actors and movable objects can all block light. Local shadow rays test the segment up to the sampled emitter. Interior and exterior observation can stage missing vertex or index streams from GPU buffers. Readback and publication are asynchronous, so new geometry can take several frames to appear. On a cold start the renderer prioritizes solid blockers ahead of supplemental cutouts and animated vegetation. If memory runs short it can publish the original shadow set first.

Baked cutouts retain their triangle silhouettes. Other cutouts use the same material threshold and 32 by 32 alpha tile in every DXR pass. Opaque parts in a mixed actor mesh remain solid while textures load. Cutouts with missing UVs, unavailable triangle pages or unresolved textures are skipped. Static light guides wait for the alpha lookup to finish and rebuild when static geometry or alpha tiles change. Tracy reports outstanding texture requests in `DX12.Illumination.PendingCutouts`.

Vegetation reuses the mesh BLAS. A separate secondary TLAS is refitted with per-placement transforms sampled from the raster wind and collision inputs. The transform approximates bending between the root and tip. Individual blades and branches may differ from raster animation. Unavailable motion resources fall back to the original scene.

Rigid movers can refit their acceleration structure while the instance count remains stable. The renderer reuses unchanged dynamic material records and UV uploads while refreshing geometry bindings. When DX12 work backs up, spare shader compilation workers can help with queued tasks. The scheduler reserves capacity for compilation and stops requesting assistance under load.

### Checking coverage

Select **Raster and DXR coverage** under **Shadow diagnostic overlay** with **All geometry** selected. The view requests full-resolution primary hits. Green indicates agreement, magenta a raster surface missed by DXR, red a DXR hit behind the visible surface and blue a closer or extra DXR hit. Black indicates empty space in both views. The comparison measures camera depth and cannot verify occlusion behind the first surface. Turn the overlay off before timing the frame.

The DX12 `illumination` query reports current settings. The `status` query includes `tlas.pendingInstances` for the initial publication, `tlas.uniqueBlas`, `tlas.blasBytes`, `tlas.tlasBytes`, `tlas.illuminationOnly`, `tlas.illuminationCutouts`, `taskPool.shaderWorkers` and `taskPool.assistedTasks`. In Tracy, `DX12.Illumination.SharedReceiver` reports whether the shadow frame supplied the receiver texture, `DX12.Illumination.Regenerated` reports whether FSR processed diffuse GI and `DX12.Characters.MoverRefit` reports mover refits.
