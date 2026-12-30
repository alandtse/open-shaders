# Raytraced Illumination

Select **Raytraced Illumination** in **DX12 Mode** and restart the game. Existing DX12 installations default to **RT Shadows**. The mode requires DXR 1.1 and the matching DXIL and shader sources. It keeps raster visibility, effects, upscaling and presentation. NativeLLF replaces Light Limit Fix. This mode also replaces TruePBR, Screen Space GI and Dynamic Cubemaps for the session, preserving their saved settings.

## Native materials

After a successful Illumination boot, the log reports `Native material loading active, TruePBR disabled`. The plugin skips TruePBR setup, conversion hooks, shader preloads and extra D3D11 texture bindings. Switching back to RT Shadows or disabling DX12 takes effect after a restart. Install the plugin, DXIL and shader sources together because the hit record layout changed.

The NIF reader keeps the base color, normal, UV transform and emission data. Raster materials still supply direct shading and the visible surface. For GI and reflections the DX12 material pass looks up the primary instance, primitive and barycentrics in the matching static or moving scene. An incompatible raster draw cannot override the primary depth.

A marked mesh can name its response map in slot 5. Other sets must use an `_rmaos.dds` name to avoid interpreting a legacy mask as a material. Terrain uses the dominant layer when its diffuse path identifies one response map. The texture worker reads small linear RGBA tiles inside the existing atlas budget. Coverage and glass requests have priority.

| Channel | Effect |
| --- | --- |
| Red | Roughness scaled by the material, then adjusted by the reflection controls |
| Green | Metalness shifts reflection color toward the base color and reduces diffuse bounce |
| Blue | Material occlusion attenuates diffuse bounce independently of screen-space AO |
| Alpha | Scales dielectric reflectance. Alpha cutouts still come from the diffuse map. |

Missing and pending maps preserve the raster response. Without UVs or available tile space the renderer uses mean RGB and the material's dielectric level. Offscreen GI uses averages. Without reconstruction the renderer packs the dry surface response into two existing channels. This reduces color precision and avoids allocating extra guide layers.

This path omits TruePBR-specific glints, coats, displacement, fuzz, projected material overrides and JSON tuning. Grass and direct shading use the regular raster path. The current landscape seam fix requires TruePBR and switches off with it.

Once FXC compilation finishes at the main menu, **Compiling DX12 pipelines** shows progress for the selected mode. Completed pipelines are reused across cells. Loading a save early can still require preparation in the world. Scene geometry and lighting data are prepared separately.

With the DX12 runtime FSR upscaler active, **Upscaling** offers **FSR automatic exposure** (on by default). Turn it off to set **FSR manual exposure** from 0.125 to 8.0. A value of 1.0 is neutral. This control is independent of illumination reconstruction.

## Illumination controls

Use the **Denoiser** selector separately under **Direct light and shadows**, **Global illumination**, ray-traced **Ambient occlusion** and **Reflections**. Water shares the reflections selector. Screen-space AO uses the existing depth-based path and has no reconstruction selector.

| Choice | Direct light and shadows | GI, ray-traced AO and reflections |
| --- | --- | --- |
| Off | Publish this frame's visibility without temporal or spatial filtering | Keep the raw channel. The compositor can still fill missing positions on sparse grids |
| Performance | Estimate bounds from 9 positions, then filter at steps 1, 2 and 4 | One recurrent blur with up to 12 taps on fresh pixels and 4 on settled pixels |
| Native reconstruction (default) | Estimate bounds from 25 positions, then filter at steps 1, 2, 4 and 8 | Two recurrent blurs with up to 24 taps per pass on fresh pixels and 8 on settled pixels |

**Off** leaves the signal enabled. Disable a signal separately to stop its rays. Performance and Native reconstruction both use motion, surface checks and feedback. If GI and AO use different modes they still share one texture. The second pass preserves any Performance channel, and the final pass copies any unfiltered channel from the raw input.

### Reconstruction settings

**History limit** bounds sample age. **History weight** biases accumulation toward older values above 0.50 and toward new values below it. Zero for either setting disables reuse. **Spatial strength** scales the spatial filter. **Minimum normal agreement**, **Relative depth tolerance** and **Edge protection** control which neighbors and reprojected samples can contribute. Reset restores the controls for just the selected signal.

| Signal | Starting settings | History limit | Normal agreement | Depth tolerance |
| --- | --- | --- | --- | --- |
| Direct light and shadows | Direct lighting, shadows and stochastic sampling on, 2 lamp rays | 32 | 0.50 | 0.020 |
| Diffuse GI | On, offscreen on, strength 1.20, distance 8192 | 32 | 0.30 | 0.010 |
| Ray-traced AO | Radius 32, strength 1.00 | 32 | 0.30 | 0.010 |
| Reflections | Opaque and water on, glossiness 0.50, distance 8192 | 16, water at most 2 | 0.30 | 0.010 |

All four start at spatial strength 1.00, history weight 0.50 and edge protection 1.00. These are limits. Reprojection rejects incompatible surfaces. Moving receivers, changed light, disocclusions and reflection motion can shorten history further. GI analyzes lighting changes in tiles. AO uses its own age and surface checks and can run alone without the tile pass. Reflections follow the projected hit and fall back to surface motion if necessary.

Older presets keep their indirect sampling patterns and custom filter values within the new ranges. Old default filters migrate to the values above. An explicit `direct.denoise=false` selects Off. The old recurrent toggles and diffuse FSR Ray Regeneration selector are retired. FSR upscaling and frame generation are separate.

### Sampling

The shared camera pass traces at the internal render resolution before upscaling. Direct visibility uses that grid. GI, ray-traced AO and reflections each have independent sampling switches.

| Quarter trace | Checkerboard | Scheduled positions per signal                  |
| ------------- | ------------ | ----------------------------------------------- |
| Off           | Off          | Every pixel                                     |
| Off           | On           | Alternate pixels, exchanging parity each frame  |
| On            | Off          | One rotating position in each 2×2 block         |
| On            | On           | One rotating position in alternating 2×2 blocks |

With both switches on for one signal, it takes eight frames to visit all positions. Partial blocks at odd edges use the last valid row or column. A scheduled position can still skip work on a camera miss or a nonreflective material. Ray-traced AO shares the diffuse ray wherever the masks overlap.

### Water and opaque reflections

**Trace water reflections** gives visible water priority over the submerged opaque surface for the specular ray. Water shares the reflections grid and denoiser. **Water reflection strength** starts at 0.35 and moves in 0.01 steps. At 0.00 the water reflection is disabled. At 1.00 the flat mirror replaces the diffuse water contribution. Local highlights, sunlight and fog still apply. The model uses procedural wave normals that flatten as the slider approaches 1.00.

The receiver checks up to eight nearby, nearly horizontal water surfaces as well as cell water levels. This covers raised pools and banks in dry cells. The local bounds refresh every 16 frames and on scene resets. Approximate bounds, unregistered surfaces and steep water can still give incorrect coverage. At shorelines, reconstruction can use nearby samples on the same plane when a coarse grid sample lands on an actor or a bank.

Raytraced Illumination uses the positions of up to eight nearby straight or curved ocean wave objects to lift the water surface. The renderer subdivides the water mesh and raises small patches inside those footprints. The displaced water keeps its usual material, reflections and refraction. The separate wave sheets, foam and spray are hidden. Wave amplitude controls the height, and setting **Water reflection strength** to 1.00 flattens the surface. The effect requires a matching water surface at the placement height.

**Reflection glossiness** affects opaque reflections. The default 0.50 preserves the material's gloss. Lower values widen the reflection lobe and higher values sharpen it. Opaque reflection strength is independent of water weight.

**Focus on glossy reflections** starts on. Weak, rough surfaces skip the reflection ray. The compositor checks the full-resolution material again so a neighboring polished surface cannot light a rejected pixel. Strong reflectors keep a wider range of gloss. Turning this option off restores the full material range. **Maximum surface roughness** still limits trace eligibility.

Dynamic workload budgeting uses pre-frame-generation timing to raise the minimum gloss for weak reflectors from 0.60 to at most 0.72 under load. The Dev tab shows the current threshold. This adjustment preserves saved settings, water and the trace grids.

Both filtered modes check isolated bright opaque reflections before accumulation. The check uses the trace grid, neighboring surface guides and the previous reflection. **Soften isolated highlights into a glow** starts off. Enable it for tighter peak compression with a small color-preserving glow. It also works when the reflection footprint is smaller than a pixel. Water skips this conversion.

### Fire

Raytraced Illumination renders supported campfires, braziers, torches and candles as world-space volumes. Each flame stays anchored to its fuel source as the camera moves. You can pause time and orbit a brazier to see the gaps between curls change and the logs hide parts of the flame.

A single instanced pass runs at the end of world rendering. Each camera ray enters the volume, accumulates light and opacity through a procedural 3D temperature field and stops at the nearer of the volume exit and the opaque scene surface. Nearby plumes use up to 56 samples per ray and candles use up to 20. Distant flames use fewer samples. The volume stays outside the DXR acceleration structure. Translucent objects that write no depth cannot block the fire.

Large flames move 1.85 times as fast as before and candles move 1.35 times as fast. Each flame has its own brightness pulse, with a gentler response for candles. The renderer matches flames drawn in the preceding world pass to nearby warm point lights. Those lights flicker on surrounding surfaces, first-person objects and secondary hits in global illumination and reflections. A stationary light keeps flickering when you turn away from the flame, as long as it stays in the scene. Shadow origins and gameplay light levels stay fixed. A fire without a matching light still flickers visibly but adds no light to its surroundings.

Wind bends the plume above the fuel. Rain shortens and cools it when **Wetness Effects** supplies a rain signal. Exterior weather applies across the cell, including under roofs. Interior flames ignore weather. Candles have a narrower, steadier profile. Fire brightness, tint and saturation controls still apply.

The renderer identifies supported stock and EmbersHD layers by texture, palette and mesh names. It groups nearby emitters and draws up to 128 distinct volumes per world pass. It keeps the original effect when a shader or depth buffer is unavailable, the source is unsupported or the batch is full. Smoke, sparks and spell effects keep their own materials.

### Direct light and shadows

**Direct lighting** handles local lamps and the dominant directional light indoors and outdoors. For a comparison with the same lighting and no visibility tests, leave **Direct lighting** enabled and turn **Cast shadows** off. This binds full visibility, skips the direct shadow dispatch and disables shadow rays at secondary hits. GI, reflections and AO remain available. Selecting Off in the denoiser instead shows raw traced shadows.

To isolate a dark duplicate, leave **Direct lighting** and **Cast shadows** on. The two character controls default to on and apply to the player and NPCs, including equipment. The visible models stay in the raster pass in every combination.

| Character ray visibility | Character shadow casting | What the rays see |
| --- | --- | --- |
| On | On | Normal character hits and shadows |
| Off | On | Camera, GI, reflection and AO rays pass through characters. Characters still block light. |
| On | Off | Characters remain visible to rays but no longer block lamp or sun rays. |
| Off | Off | Both tests ignore characters. Rigid objects retain their normal ray masks. |

The initial traversal still supplies depth from its nearest eligible hit. With visibility on and casting off, the contact pass skips moving objects because the signed depth distinguishes movers from static surfaces but cannot identify individual actors. Static contacts stay enabled.

With shadows enabled, disabling direct lighting or encountering a direct pass failure selects the older per-light visibility path. It can take time to repopulate the light inventory. Raster shadow maps return if delivery stops. Standalone **RT Shadows** retains its own controls and tracing path.

The pass samples lamps in proportion to their unshadowed contribution and stores the share of lamp light (RGB) and sunlight (A) that arrives. Materials evaluate their own BRDF and multiply by it. Fog, particles, water, grass and the first-person view read the same ratio from three camera-centered 96³ grids with 8, 24 and 80 unit cells. Shadows on them are therefore coarser away from the camera.

The screen filter keeps moving occluders separate from static visibility. Moving receivers use up to six samples and the blocked component uses up to eight. The screen denoiser controls do not disable the separate volume update used by forward materials. **Trace dominant light** includes the sun. **Stochastic emitter sampling** samples across lamp and sun disks. **Trace shadows at secondary hits** controls additional visibility tests for offscreen GI and reflections while **Cast shadows** is on.

| Control                                   | Default | Notes                                                                                            |
| ----------------------------------------- | ------- | ------------------------------------------------------------------------------------------------ |
| Lamp rays per pixel                       | 2       | 1 to 4                                                                                           |
| Lamp size, Size lamps by reach            | 8, on   | Emitter radius in game units. Inverse-square size affects only falloff                           |
| Coloured shadows                          | On      | Glass tints light and other blended surfaces dim it                                              |
| Glowing surfaces light the room, strength | On, 1   | Up to 64 emissive patches act as lamps. Patches beside a placed lamp are skipped                 |
| Contact shadows, length                   | On, 6   | Screen-space march for the first few units                                                       |
| Surface detail shadows                    | 1       | Normal-map self-shadowing. Height maps use their own                                              |
| Sun softness                              | 0.5°    | Angular diameter                                                                                 |
| Lamp fixture clearance                    | 32      | Upper limit for ignoring the mesh that holds a lamp. The amount used is measured per lamp        |
| All lamps cast shadows                    | On      | Off keeps shadows only for authored shadow casters                                               |
| Game ambient light                        | 0       | Share of the authored ambient and unshadowed directional light that remains. Requires diffuse GI |

In interiors, sunlight enters a room only through the windows Interior Sun knows, unless **Detect Physical Openings** is on. Then gaps in the walls admit it as well. Window masks from Interior Sun supply the window bars. Rules limited to named meshes do not apply because the ray scene stores no mesh name. Moving glass tints light like fixed glass, unless its material is animated or an actor wears it. Rigid moving objects that glow act as lamps. Glowing parts of actors light the room only through GI. A lamp placed inside solid geometry shines out through that one object if its surface is within 128 units.

## Frame sequence

1. The primary DXR traversal exports signed camera distance for active consumers. Negative distance identifies a moving surface. Zero identifies a miss. With unified direct lighting, this step skips allocating and reconstructing the legacy per-light mask.
2. The direct pass computes lamp and sun visibility from the receiver, filters it according to the direct selector and supplies it to the raster materials. The unshadowed comparison uses a small constant visibility binding.
3. The deferred pass captures materials, radiance and motion. A shared DXR dispatch traces GI, reflections and ray-traced AO. The initial traversal determines depth. A mismatched raster draw cannot supply the origin. Screen-space AO alone uses raster depth.
4. Reconstruction operates at render resolution. A failed recurrent setup can use the compact filter, and missing guides can fall back to the spatial resolve. GI multiplies the receiving material, AO attenuates ambient light and forward water reads the specular result for its plane.

## DevBench

The DX12 `illumination` query returns settings. The `reconstruction` command accepts a partial object with the same fields. For example, `{"direct":{"enabled":true,"shadows":false},"giMode":1}` enables the unshadowed comparison and Performance GI. The selectors `direct.mode`, `giMode`, `aoMode` and `reflectionMode` accept 0 for Off, 1 for Performance and 2 for Native reconstruction. The matching filter objects are `direct.filter`, `giNative`, `aoNative` and `reflectionNative`.

The `status` query reports `directLighting.replacesShadowMaps`, `directLighting.failed`, `shadowMapDrawsSkipped` and `shadowMapDrawsExecuted`. The last indirect submission reports both filtered modes together in `reconstruction.native` and requested signals routed to a fallback in `reconstruction.fallback`. The bits are GI 1, reflections 2 and AO 256. Off contributes no bits.

## Scene coverage and limits

When a reflected object has a geometry hit but no triangle shading data, the renderer uses its average material, emission and ambient lighting. Current-frame reuse checks the distance and plane of the visible surface. Only static receivers populate the persistent cache. Entries expire after 12 frames and require a matching one-unit cell and a compatible normal. Changes to static geometry or its alpha coverage invalidate the cache. Reconstruction history survives them and rejects mismatched depth and normals per pixel. Offscreen GI uses material averages. Reflections use 32 by 32 texture tiles, with averages for missing UVs or unavailable tile space. Fine details can disappear. Unsupported or unloaded geometry cannot contribute.

Camera, shadow, GI, AO and reflection rays include the same admitted solids. Terrain, streamed object and tree LOD, grass, actors and movable objects can all block light. Local shadow rays test the segment up to the sampled emitter. Interior and exterior observation can stage missing vertex or index streams from GPU buffers. Readback and publication are asynchronous, so new geometry can take several frames to appear. On a cold start the renderer prioritizes solid blockers ahead of supplemental cutouts and animated vegetation. If memory runs short it can publish the original shadow set first.

Baked cutouts retain their triangle silhouettes. Other cutouts use the same material threshold and 32 by 32 alpha tile in every DXR pass. Opaque parts in a mixed actor mesh remain solid while textures load. Cutouts with missing UVs, unavailable triangle pages or unresolved textures are skipped. Static light guides wait for the alpha lookup to finish and rebuild when static geometry or alpha tiles change. Tracy reports outstanding texture requests in `DX12.Illumination.PendingCutouts`.

Vegetation reuses the mesh BLAS. A separate secondary TLAS is refitted with per-placement transforms sampled from the raster wind and collision inputs. The transform approximates bending between the root and tip. Individual blades and branches may differ from raster animation. Unavailable motion resources fall back to the original scene.

When a player pose is still being skinned, the renderer can defer early traversal until the first consumer. It never waits for the worker. A reused player pose follows the current transform of the same visual root, including its traversal bounds. Changing perspective or replacing the root invalidates that placement. A rejected capture can retain a previous pose only within the existing four-frame lifetime. Limb motion can still lag when skinning falls behind.

Rigid movers can refit their acceleration structure while the instance count remains stable. The renderer reuses unchanged dynamic material records and UV uploads while refreshing geometry bindings. When DX12 work backs up, spare shader compilation workers can help with queued tasks. The scheduler reserves capacity for compilation and stops requesting assistance under load.

### Checking coverage

Select **Raster and DXR coverage** under **Shadow diagnostic overlay** with **All geometry** selected. The view requests full-resolution primary hits. Green indicates agreement, magenta a raster surface missed by DXR, red a DXR hit behind the visible surface and blue a closer or extra DXR hit. Black indicates empty space in both views. The comparison measures camera depth and cannot verify occlusion behind the first surface. Turn the overlay off before timing the frame.

The DX12 `illumination` query reports current settings. The `status` query includes `tlas.pendingInstances` for the initial publication, `tlas.uniqueBlas`, `tlas.blasBytes`, `tlas.tlasBytes`, `tlas.illuminationOnly`, `tlas.illuminationCutouts`, `taskPool.shaderWorkers` and `taskPool.assistedTasks`. In Tracy, `DX12.Illumination.SharedReceiver` reports whether the shadow frame supplied the receiver texture, `DX12.Illumination.Reconstructed` reports the indirect reconstruction mask and `DX12.Characters.MoverRefit` reports mover refits.
