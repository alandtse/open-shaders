# Raytraced Illumination

Select **Raytraced Illumination** in **DX12 Mode** and restart the game. Existing DX12 installations default to **RT Shadows**. The mode requires DXR 1.1 and the matching DXIL and shader sources. It keeps the raster renderer, PBR materials, effects, upscaling and presentation. NativeLLF replaces Light Limit Fix. The new mode also replaces Screen Space GI and Dynamic Cubemaps for the session, preserving their saved settings.

## Illumination controls

The **Illumination** tab has four sections. All signals start with quarter tracing on and checkerboarding off. Existing saved settings take precedence. Missing settings inherit the defaults below.

| Section | Denoiser | Initial settings |
| --- | --- | --- |
| Shadows | FSR Ray Regeneration | Dominant light and stochastic sampling on, local radius 1.00 game unit, angular radius 0.27°. Normal strength 128, stability bias 0.100, Gaussian kernel relaxation 0.705 |
| Global illumination, diffuse | FSR Ray Regeneration | Diffuse GI and offscreen GI on, strength 1.20, distance 8192 game units. Normal strength 16, radiance clipping 4 standard deviations |
| Global illumination, specular | FSR Ray Regeneration | Off by default, strength 1.00. Shares distance and offscreen lighting with diffuse GI |
| Ambient occlusion | Native universal | Ray traced, radius 32 game units, strength 1.00. The screen-space alternative uses raster depth and has no ray settings |
| Reflections | Native universal only | Glossy, highly reflective and water surfaces on, glossiness 0.50, water strength 0.35 |

**Quarter trace** takes one sample per 2 by 2 block, rounding each dimension up at odd edges. **Checkerboard** traces alternating pixels of that signal's grid each frame. Both can run together for approximately one sample per eight viewport pixels. Reconstruction fills the viewport, including the last row and column. The camera traversal uses the finest grid needed by the active signals. A full-resolution signal can therefore increase shared work even if the remaining signals use quarter tracing.

**Native universal** filters ray-traced AO, specular GI and reflections independently. Each uses nearby samples and one reprojected frame. The history contains the previous spatial result before temporal blending, so older frames cannot feed back. Smooth mirrors preserve sharp traced samples. Each section exposes spatial strength (1.00), previous frame weight (0.50), minimum normal agreement (0.900) and relative depth tolerance (0.015). Zero temporal weight disables history reuse for that signal. A camera cut, scene change or frame gap invalidates history.

**FSR Ray Regeneration** gives each selected signal its own context and history. Expand its settings to override cross-bilateral normal strength, stability bias, maximum radiance, radiance clipping, Gaussian kernel relaxation or disocclusion threshold. Unchecked controls use the provider defaults. **Reset signal to FSR defaults** clears just that group's overrides. Separate contexts cost GPU memory. If the provider is unavailable, rejects a setting or cannot process the signal, that signal falls back to Native. Grids below 64 pixels on either axis use Native.

FSR uses its scalar ambient occlusion provider for AO. This provider can produce duplicate resource barrier warnings in the D3D12 debug layer. Native remains the AO default.

### Specular GI and reflections

**Global illumination** includes an optional **Enable specular GI** checkbox for rough surfaces. It works independently of diffuse GI and has its own strength, trace grid, checkerboard and denoiser controls. The GI distance and offscreen GI controls apply to both GI signals. Older profiles keep specular GI off. The new signal inherits saved FSR reflection tuning if it has no settings of its own.

**Reflections** covers glossy or highly reflective materials and water. These surfaces always use native reconstruction. On an opaque surface the renderer uses the strongest RGB specular weight as a proxy for metal reflectance. A weight of at least 0.16 or material gloss of at least 0.70 selects native reflections. On moving surfaces the gloss threshold drops to 0.45 to retain highlights on characters, weapons and armor. The thresholds apply to the original material before the reflection glossiness slider. A matte part of the same mesh can therefore receive specular GI.

Each receiver can request at most one specular ray. Disabling one path leaves its surfaces on ambient fallback. Native reflection radiance is excluded from FSR inputs and its pixels are protected from FSR writes. Native reconstruction checks the receiver type before reusing a nearby sample or a history value.

### Water and opaque reflections

**Trace water reflections** gives visible water priority over the submerged opaque surface for the specular ray. Water shares the reflections grid and denoiser. **Water reflection strength** starts at 0.35 and moves in 0.01 steps. At 0.00 the water reflection is disabled. At 1.00 the flat mirror replaces the diffuse water contribution. Local highlights, sunlight and fog still apply. The model uses procedural wave normals that flatten as the slider approaches 1.00.

The receiver checks up to eight nearby, nearly horizontal water surfaces as well as cell water levels. This covers raised pools and banks in dry cells. The local bounds refresh every 16 frames and on scene resets. Approximate bounds, unregistered surfaces and steep water can still give incorrect coverage. At shorelines, reconstruction can use nearby samples on the same plane when a coarse grid sample lands on an actor or a bank.

**Reflection glossiness** affects opaque reflections. The default 0.50 preserves the material's gloss. Lower values widen the reflection lobe and higher values sharpen it. Opaque reflection strength is independent of water weight.

### Direct shadows

**Trace dominant light** uses the exterior scene's directional light, including when there are no local lights. **Stochastic emitter sampling** samples across local emitters and the directional light's disk. The separate **Soft Shadows** controls apply only to standalone **RT Shadows**. Increasing either radius generally widens the corresponding penumbra.

Local and directional visibility share one reconstruction pass and one history. FSR receives a single direct diffuse signal. It carries weighted local visibility and directional visibility in different color channels. The reconstructed mask retains the source pixel and depth for the individual light visibility bits. The filtered aggregate may dim a fully lit sample. It cannot brighten a blocked light or redistribute visibility among overlapping lights. **Trace shadows at secondary hits** separately controls visibility tests when shading offscreen surfaces.

## Frame sequence

1. The shadow queue uploads changed light data and traces primary visibility. Static light guides are used where the sampling pattern permits them. The camera traversal supplies a signed distance to the shadow and indirect passes. Negative distances identify moving surfaces and zero marks a miss. Surface lighting rejects samples whose camera distance disagrees with the visible raster surface. Raster depth never supplies a missing ray hit.
2. DX12 reconstructs the shadow mask before lighting consumes it. When directional visibility is unavailable the existing raster directional shadow remains in effect. Standalone **RT Shadows** retains its inline-query path.
3. The first visibility consumer waits on the shared shadow fence. With no direct shadows the wait moves to the deferred handoff. The deferred pass captures material, radiance and motion guides. A shared DXR dispatch traces diffuse GI, specular GI, reflections and ray-traced AO. AO uses the diffuse GI ray at coincident samples and a short ray elsewhere.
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

The DX12 `illumination` query reports current settings. The `status` query includes `tlas.pendingInstances` for the initial publication, `tlas.uniqueBlas`, `tlas.blasBytes`, `tlas.tlasBytes`, `tlas.illuminationOnly`, `tlas.illuminationCutouts`, `taskPool.shaderWorkers` and `taskPool.assistedTasks`. In Tracy, `DX12.Illumination.SharedReceiver` reports whether the shadow frame supplied the receiver texture, `DX12.Illumination.Regenerated` reports the indirect signals processed by FSR and `DX12.Characters.MoverRefit` reports mover refits.
