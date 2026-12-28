# Raytraced Illumination

Select **Raytraced Illumination** in **DX12 Mode** and restart the game. Existing DX12 installations default to **RT Shadows**. The mode requires DXR 1.1 and the matching DXIL and shader sources. It keeps the raster renderer, PBR materials, effects, upscaling and presentation. NativeLLF replaces Light Limit Fix. The new mode also replaces Screen Space GI and Dynamic Cubemaps for the session, preserving their saved settings.

## Illumination controls

The **Illumination** tab has four independent sampling and reconstruction groups. Their initial settings are shown below. The screen-space AO alternative uses its own depth samples and has no ray settings.

| Signal | Initial trace grid | Special controls |
| --- | --- | --- |
| Direct shadows | Full | Dominant light on, stochastic emitter sampling off |
| Global illumination | Quarter | Strength, reach and offscreen shading |
| Reflections, including water | Quarter | Strength, glossiness, maximum roughness, reach, offscreen shading and water weight |
| Ray-traced ambient occlusion | Quarter when enabled | AO starts off. Set it to ray traced to tune radius, strength and reconstruction |

**Quarter trace** takes one sample per 2 by 2 block, rounding each dimension up at odd edges. **Checkerboard** traces alternating pixels of that signal's grid each frame. Both can run together for approximately one sample per eight viewport pixels. Reconstruction fills the viewport, including the last row and column. The camera traversal uses the finest grid needed by the active signals. A full-resolution signal can therefore increase shared work even if the remaining signals use quarter tracing.

**Native universal** is the default, with checkerboarding off. **FSR Ray Regeneration** gives each selected signal its own context and history. Expand its settings to override cross-bilateral normal strength, stability bias, maximum radiance, radiance clipping, Gaussian kernel relaxation or disocclusion threshold. Unchecked controls use the provider defaults. **Reset signal to FSR defaults** clears just that group's overrides. Separate contexts cost GPU memory. If the provider is unavailable, rejects a setting or cannot process the signal, that signal falls back to Native. Grids below 64 pixels on either axis use Native.

### Water and opaque reflections

**Trace water reflections** gives visible water priority over the submerged opaque surface for the specular ray. Water shares the reflections grid and denoiser. **Water reflection strength** starts at 0.35 and moves in 0.01 steps. At 0.00 the water reflection is disabled. At 1.00 the flat mirror replaces the diffuse water contribution. Local highlights, sunlight and fog still apply. The model uses a locally flat plane with procedural wave normals that flatten as the slider approaches 1.00.

**Reflection glossiness** affects opaque reflections. The default 0.50 preserves the material's gloss. Lower values widen the reflection lobe and higher values sharpen it. Opaque reflection strength is independent of water weight.

### Direct shadows

**Trace dominant light** uses the exterior scene's directional light, including when there are no local lights. **Stochastic emitter sampling** samples across local emitters and the directional light's disk. Start with a local radius of 4 game units and a directional angular radius of 0.27 degrees. Increasing either radius generally widens the corresponding penumbra.

Local and directional visibility share one reconstruction pass and one history. FSR receives a single direct diffuse signal. It carries weighted local visibility and directional visibility in different color channels. The reconstructed mask retains a source pixel for the per-light visibility bits and adjusts those values using the filtered aggregate. This is an approximation where multiple overlapping lights cast different shadows. **Trace shadows at secondary hits** separately controls visibility tests when shading offscreen surfaces.

## Frame sequence

1. DXR builds static light guides and traces primary visibility on the shadow queue. The camera traversal supplies a signed distance to the shadow and indirect passes. Negative distances identify moving surfaces and zero marks a miss. Raster depth cannot veto a DXR hit or replace a missing receiver.
2. DX12 reconstructs the shadow mask before lighting consumes it. When directional visibility is unavailable the existing raster directional shadow remains in effect. Standalone **RT Shadows** retains its inline-query path.
3. The deferred pass waits on the shadow fence and captures material, radiance and motion guides. A shared DXR dispatch traces GI, reflections and ray-traced AO. AO uses the GI ray at coincident samples and a short ray elsewhere.
4. DX12 reconstructs the indirect signals. The deferred composite applies the material response and AO. Forward water reads the same specular result.

Without active indirect rays, the shadow pass skips exporting receivers. With no shadow lights, only the grid needed by active indirect rays is traversed. The diagnostic overlay requests the full viewport.

## Scene coverage and limits

A secondary hit can reuse current radiance from the same world-space cell. Static hits can also use cached radiance for up to 12 frames. Offscreen GI uses material averages. Reflections use 32 by 32 texture tiles, with averages for missing UVs or unavailable tile space. Fine details can disappear. Unsupported or unloaded geometry cannot contribute.

On a cold start, the shadow scene can publish before supplemental meshes finish building. The renderer collects the next terrain and vegetation snapshot after the current shadow handoff. Changes confined to those meshes preserve the static shadow guides. Material changes on rigid movers retain their BLAS.

Secondary rays can see terrain, streamed object and tree LOD, grass and cutout foliage outside the original shadow masks. Capture is asynchronous and budgeted, so newly streamed surfaces can take several frames to appear. Moving actors use the existing dynamic scene.

Vegetation reuses the mesh BLAS. A separate secondary TLAS is refitted with per-placement transforms sampled from the raster wind and collision inputs. The transform approximates bending between the root and tip. Individual blades and branches may differ from raster animation. Unavailable motion resources fall back to the original scene.

Rigid movers can refit their acceleration structure while the instance count remains stable. The renderer reuses unchanged dynamic material records and UV uploads while refreshing geometry bindings. When DX12 work backs up, spare shader compilation workers can help with queued tasks. The scheduler reserves capacity for compilation and stops requesting assistance under load.

The DX12 `illumination` query reports current settings. The `status` query includes `tlas.illuminationOnly`, `tlas.illuminationCutouts`, `taskPool.shaderWorkers` and `taskPool.assistedTasks`. In Tracy, `DX12.Illumination.SharedReceiver` reports whether the shadow frame supplied the receiver texture, `DX12.Illumination.Regenerated` reports the indirect signals processed by FSR and `DX12.Characters.MoverRefit` reports mover refits.
