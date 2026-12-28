# Raytraced Illumination

Select **Raytraced Illumination** in **DX12 Mode** and restart the game. Existing DX12 installations default to **RT Shadows**. The mode requires DXR 1.1 and the matching DXIL and shader sources. It keeps the raster renderer, PBR materials, effects, upscaling and presentation. NativeLLF replaces Light Limit Fix. The new mode also replaces Screen Space GI and Dynamic Cubemaps for the session, preserving their saved settings.

Once FXC compilation finishes at the main menu, **Compiling DX12 pipelines** shows progress for the selected mode. Completed pipelines are reused across cells. Loading a save early can still require preparation in the world. Scene geometry and lighting data are prepared separately.

With the DX12 runtime FSR upscaler active, **Upscaling** offers **FSR automatic exposure** (on by default). Turn it off to set **FSR manual exposure** from 0.125 to 8.0. A value of 1.0 is neutral. This control is independent of ray regeneration.

## Illumination controls

The **Illumination** tab has four sections. All four signals start with quarter tracing on and checkerboarding off. Existing saved settings take precedence. Missing settings inherit the defaults below.

| Section | Denoiser | Initial settings |
| --- | --- | --- |
| Shadows | Native visibility filter | Dominant light and stochastic sampling on, local radius 1.00 game unit, angular radius 0.27° |
| Global illumination | FSR Ray Regeneration | Diffuse GI and offscreen GI on, strength 1.20, distance 8192 game units. Normal strength 16, radiance clipping 4 standard deviations |
| Ambient occlusion | Native universal | Ray traced, radius 32 game units, strength 1.00. Screen-space AO uses four depth samples and adds four diagonal samples where it detects occlusion. The sampling radius follows the projected size of the AO radius |
| Reflections | Native universal | Opaque and water reflections on, glossiness 0.50, water strength 0.35 |

**Quarter trace** takes one sample per 2 by 2 block, rounding each dimension up at odd edges. **Checkerboard** traces alternating pixels of that signal's grid each frame. Both can run together for approximately one sample per eight viewport pixels. Reconstruction fills the viewport, including the last row and column. The camera traversal uses the finest grid needed by the active signals. A full-resolution signal can therefore increase shared work even if the remaining signals use quarter tracing.

Ray-traced AO and reflections always use **Native universal**. Older presets retain their sampling and native filter settings. The renderer ignores any saved FSR options for these two signals. Each filter uses nearby samples and one reprojected frame. The history contains the previous spatial result before temporal blending, so older frames cannot feed back. Smooth mirrors preserve sharp traced samples. Each section exposes spatial strength (1.00), previous frame weight (0.50), minimum normal agreement (0.900) and relative depth tolerance (0.015). Zero temporal weight disables history reuse for that signal. A camera cut, scene change or frame gap invalidates history.

Only diffuse GI can use **FSR Ray Regeneration**. Expand its settings to override cross-bilateral normal strength, stability bias, maximum radiance, radiance clipping, Gaussian kernel relaxation or disocclusion threshold. Unchecked controls use the provider defaults. **Reset signal to FSR defaults** clears the GI overrides. GI falls back to Native if the provider is unavailable, rejects a setting, fails to process the signal or receives a grid below 64 pixels on either axis.

### Water and opaque reflections

**Trace water reflections** gives visible water priority over the submerged opaque surface for the specular ray. Water shares the reflections grid and denoiser. **Water reflection strength** starts at 0.35 and moves in 0.01 steps. At 0.00 the water reflection is disabled. At 1.00 the flat mirror replaces the diffuse water contribution. Local highlights, sunlight and fog still apply. The model uses procedural wave normals that flatten as the slider approaches 1.00.

The receiver checks up to eight nearby, nearly horizontal water surfaces as well as cell water levels. This covers raised pools and banks in dry cells. The local bounds refresh every 16 frames and on scene resets. Approximate bounds, unregistered surfaces and steep water can still give incorrect coverage. At shorelines, reconstruction can use nearby samples on the same plane when a coarse grid sample lands on an actor or a bank.

**Reflection glossiness** affects opaque reflections. The default 0.50 preserves the material's gloss. Lower values widen the reflection lobe and higher values sharpen it. Opaque reflection strength is independent of water weight.

**Focus on glossy reflections** starts on. Weak, rough surfaces skip the reflection ray. The compositor checks the full-resolution material again so a neighboring polished surface cannot light a rejected pixel. Strong reflectors keep a wider range of gloss. Turning this option off restores the full material range. **Maximum surface roughness** still limits trace eligibility.

Dynamic workload budgeting uses pre-frame-generation timing to raise the minimum gloss for weak reflectors from 0.60 to at most 0.72 under load. The Dev tab shows the current threshold. This adjustment preserves saved settings, water and the trace grids. Native filters use diagonal neighbors at traced checkerboard positions and axial neighbors at holes, including on quarter-resolution grids.

**Soften isolated highlights into a glow** starts off. It reuses the native filter's compatible samples and any valid history to detect a single unusually bright contribution. The filter keeps a small amount of its color in the spatial blend. This adds arithmetic inside the existing pass and leaves water and mirror samples alone.

### Direct shadows

**Trace dominant light** uses the exterior scene's directional light, including when there are no local lights. **Stochastic emitter sampling** samples across local emitters and the directional light's disk. The separate **Soft Shadows** controls apply only to standalone **RT Shadows**. Increasing either radius generally widens the corresponding penumbra.

Local and directional visibility use separate channels of the native filter. Older presets retain the shadow sampling pattern and discard the old shadow regeneration settings. The reconstructed mask retains the source pixel and depth for the individual light visibility bits. The filtered aggregate may dim a fully lit sample. It cannot brighten a blocked light or redistribute visibility among overlapping lights. **Trace shadows at secondary hits** separately controls visibility tests when shading offscreen surfaces.

## Frame sequence

1. The shadow queue uploads changed light data and traces primary visibility. Static light guides are used where the sampling pattern permits them. The camera traversal supplies a signed distance to the shadow and indirect passes. Negative distances identify moving surfaces and zero marks a miss. Surface lighting rejects samples whose camera distance disagrees with the visible raster surface. Raster depth never supplies a missing ray hit.
2. DX12 reconstructs the shadow mask before lighting consumes it. When directional visibility is unavailable the existing raster directional shadow remains in effect. Standalone **RT Shadows** retains its inline-query path.
3. The first visibility consumer waits on the shared shadow fence. With no direct shadows the wait moves to the deferred handoff. The deferred pass captures material, radiance and motion guides. A shared DXR dispatch traces GI, reflections and ray-traced AO. AO uses the GI ray at coincident samples and a short ray elsewhere.
4. DX12 reconstructs the indirect signals. The deferred composite applies the material response and AO. Forward water reads the same specular result.

Outside coverage diagnostics the shadow pass skips exporting receivers when no indirect rays are active. With no shadow lights, only the grid needed by active indirect rays is traversed. The diagnostic overlay requests the full viewport.

## Scene coverage and limits

When a reflected object has a geometry hit but no triangle shading data, the renderer uses its average material, emission and ambient lighting. Current-frame reuse checks the distance and plane of the visible surface. Only static receivers populate the persistent cache. Entries expire after 12 frames and require a matching one-unit cell and a compatible normal. Changes to static geometry or its alpha coverage invalidate the cache and reconstruction history. Offscreen GI uses material averages. Reflections use 32 by 32 texture tiles, with averages for missing UVs or unavailable tile space. Fine details can disappear. Unsupported or unloaded geometry cannot contribute.

Camera, shadow, GI, AO and reflection rays include the same admitted solids. Terrain, streamed object and tree LOD, grass, actors and movable objects can all block light. Local shadow rays test the segment up to the sampled emitter. Interior and exterior observation can stage missing vertex or index streams from GPU buffers. Readback and publication are asynchronous, so new geometry can take several frames to appear. On a cold start the renderer prioritizes solid blockers ahead of supplemental cutouts and animated vegetation. If memory runs short it can publish the original shadow set first.

Baked cutouts retain their triangle silhouettes. Other cutouts use the same material threshold and 32 by 32 alpha tile in every DXR pass. Opaque parts in a mixed actor mesh remain solid while textures load. Cutouts with missing UVs, unavailable triangle pages or unresolved textures are skipped. Static light guides wait for the alpha lookup to finish and rebuild when static geometry or alpha tiles change. Tracy reports outstanding texture requests in `DX12.Illumination.PendingCutouts`.

Vegetation reuses the mesh BLAS. A separate secondary TLAS is refitted with per-placement transforms sampled from the raster wind and collision inputs. The transform approximates bending between the root and tip. Individual blades and branches may differ from raster animation. Unavailable motion resources fall back to the original scene.

Rigid movers can refit their acceleration structure while the instance count remains stable. The renderer reuses unchanged dynamic material records and UV uploads while refreshing geometry bindings. When DX12 work backs up, spare shader compilation workers can help with queued tasks. The scheduler reserves capacity for compilation and stops requesting assistance under load.

### Checking coverage

Select **Raster and DXR coverage** under **Shadow diagnostic overlay** with **All geometry** selected. The view requests full-resolution primary hits. Green indicates agreement, magenta a raster surface missed by DXR, red a DXR hit behind the visible surface and blue a closer or extra DXR hit. Black indicates empty space in both views. The comparison measures camera depth and cannot verify occlusion behind the first surface. Turn the overlay off before timing the frame.

The DX12 `illumination` query reports current settings. The `status` query includes `tlas.pendingInstances` for the initial publication, `tlas.uniqueBlas`, `tlas.blasBytes`, `tlas.tlasBytes`, `tlas.illuminationOnly`, `tlas.illuminationCutouts`, `taskPool.shaderWorkers` and `taskPool.assistedTasks`. In Tracy, `DX12.Illumination.SharedReceiver` reports whether the shadow frame supplied the receiver texture, `DX12.Illumination.Regenerated` reports whether FSR processed diffuse GI and `DX12.Characters.MoverRefit` reports mover refits.
