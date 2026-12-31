# Raytraced Illumination

Select **Raytraced Illumination** in **DX12 Mode** and restart the game. Existing DX12 installations default to **RT Shadows**. The mode requires DXR 1.1 and the matching DXIL and shader sources. It keeps raster visibility, effects, upscaling and presentation. NativeLLF replaces Light Limit Fix. This mode also replaces TruePBR, Screen Space GI, Screen Space Shadows and Dynamic Cubemaps for the session, preserving their saved settings.

## Native materials

After a successful Illumination boot, the log reports `Native material loading active, TruePBR disabled`. The plugin skips TruePBR setup, conversion hooks, shader preloads and extra D3D11 texture bindings. Switching back to RT Shadows or disabling DX12 takes effect after a restart. Install the plugin, DXIL and shader sources together because the hit record layout changed.

The native reader retains marked NIF flags, texture slots, live texture transforms and addressing. It reads authored texture sets and projected material definitions from PBRTextureSets and PBRMaterialObjects. Patched meshes supply the NIF values. The plugin does not run patcher rules. A native slot 5 map supplies roughness, metallic, occlusion and dielectric reflectance in RGBA order. The loader treats ordinary environment masks separately. A conventional parallax mesh can supply red-channel height in slot 3. For eligible environment-mapped meshes, DX12 checks the average RGBA of slot 5 before using red for environment strength, green for gloss, blue for metallic and alpha for height. Grayscale and opaque masks keep their ordinary environment behavior. A black RGB mask with intermediate alpha can still provide height.

The initial DXR hit supplies depth, instance, primitive and barycentrics. The deferred DX12 pass combines the primary material record with the visible G-buffer attributes for physical direct light, ambient light, GI and reflections. A valid physical result replaces the raster contribution, including separate specular light. Direct lighting also works with GI, reflections and shadow rays disabled. Disabling direct lighting retains raster direct shading. Skin keeps its raster scattering pass.

For eligible deferred draws with direct visibility bound, DX12 takes over mesh parallax, complex materials and height shadows from Extended Materials. The existing controls still apply. Height maps shift material coordinates and shade nearby relief without changing ray depth or silhouettes. Height shadows run independently of normal-map microshadows. Terrain interpolates vertex weights, with up to six base layers and two seam layers. A missing weight stream uses the available mesh material. Native shading approximates fabric sheen, hair highlights, thin transmission, coats, projected surfaces and glints. The native resolve blends displaced color and normals with the original high-resolution raster detail. Virtual texture page baking, terrain transitions and legacy land without a physical texture set still use the raster path. Weather and actor films use the raster layer and normal. These are approximations, particularly at UV seams, on animated materials and outside the camera view.

Coverage uses 32 by 32 tiles. The native worker prioritizes response maps and selects larger detail tiles by projected bounds. The base atlas is capped at 32 MiB and detail at 128 MiB subject to local memory headroom. The finest requested side is 1024 pixels. Material receivers use seven RGBA16F planes when budget permits, independent of the reconstruction setting. The optional primary identity still costs 12 bytes per pixel per allocated slot. Missing detail falls back to the base tile or its RGBA mean. An unresolved glow map contributes no emission.

Thin cloth and foliage support illumination from the reverse face. With the material buffer available, DX12 computes opacity responses for rim, isotropic fabric and anisotropic fabric in a 128 by 128 table. It reserves 256 KiB alongside the radiance cache. Forward draws interpolate the response using opacity and angle, retaining mesh overrides and the original draw order. A missing table falls back to the original alpha calculation. Skin scattering and final transparent blending stay in raster.

Actor capture skips hidden dismember partitions. Non-depth-writing actor parts can cast shadows without appearing in primary or indirect hits. The closest eligible DXR hit supplies depth. A skinned mesh in the acceleration structure provides ray intersections. Its color comes from the same opaque pixel as the visible draw. If the ray misses, visible glossy surfaces can still use local reflected ambient.

### Raster work during RT Illumination

Screen Space Shadows stays unloaded for the session, including its directional sweep, local contact pass and textures. Hair skips its extra raster depth marches for the sun and lamps. Native contact shadows sample the signed DXR depth. Grass, distant trees and hair can lose fine self-shadowing where native visibility is unavailable. The engine's SSAO is suppressed only after an AO composite has current primary depth and, for ray-traced AO, valid output textures. Its setting is restored at present and the INI is unchanged.

Native parallax draws skip D3D11 height pyramid generation. Fully blocked lamp lighting skips the raster light loop. The composite reconstructs position from the full-resolution DXR distance and uses the same buffer for spatial recovery. Raster depth remains available for sky motion, uncovered pixels and the two depth diagnostics. Temporal filters compare DXR depths between frames.

#### Direct lighting on opaque surfaces

With **Direct lighting** and **Cast shadows** enabled, the direct pass publishes the current hit's material class and actor membership alongside visibility. These tags always come from the current primitive, even when the filter reuses shadow history. No extra ray or raster depth comparison is needed.

On compatible dry, opaque physical or extended materials, including eligible armor, the pixel shader skips the raster sun BRDF and the strict and clustered lamp loops. It still writes color, ambient light, emission, normals, gloss, reflectance, material masks and motion. DX12 evaluates direct lighting at the primary hit. If a texture is unavailable during material resolution, DX12 uses the G-buffer base, normal and gloss to supply the missing direct term. A water reflection plane keeps its motion guide while the solid behind it receives light.

The handoff requires a current primary record, a matching light inventory, ready material and composite shaders and compatible targets in the same scene. The Tracy plot `DX12.Illumination.DirectHandoffReady` reports frame eligibility. Individual draws also need depth writes and a matching material class. First-person geometry, forward layers, alpha tests, decals, skin, hair, foliage, terrain and wet or coated surfaces retain raster lighting. Warm-up, unavailable material targets and the unshadowed comparison also keep raster direct light. If the entire DX12 submission fails after a draw skipped direct light, that frame may show only the remaining raster terms.

When an opaque draw and a known camera hit disagree about actor membership, the draw samples world-volume visibility. Where the material mask is available, the resolver also rejects the other surface's material and reflection guides. This check distinguishes actors from the environment. It cannot distinguish two actors or correct a stale limb pose. A later blended layer may alter the mask. Only exact dry material tags authorize the direct-light fallback. The depth comparison views below can help isolate those cases.

### Inspecting materials

In **DX12 → Dev → Material view**, select the rendered scene, base color, metallic, roughness, material AO, emission, resident side, source mip, residency and fallback, height, or primary depth agreement. The same order maps to values 0 through 10 of the devbench illumination setting **materialView**. Size is logarithmic from black to white at 1024. Mip zero is black. The resolution and mip views describe the response map or the legacy height or complex map.

Use **Primary depth agreement** with the character receiver switch on to locate a second silhouette. Green means a moving ray hit matches the visible depth. Dark blue means a matching static hit. Red means a moving hit disagrees with raster depth. Orange means a static hit disagrees or the ray missed a visible surface. Magenta means the diagnostic is unavailable. These colors describe depth agreement and do not identify the actor by name.

| Residency color | Meaning |
| --- | --- |
| Green, blue, orange | Detail tile, base tile, mean only |
| Violet, red, yellow | Pending map, missing map, marked draw without a matching set |
| Cyan, black | Feature without a response map, ordinary raster material |
| Magenta | No compatible primary record or material buffer |

For a comparison, use the same save, camera, time and weather. Inspect armor and stone with DragonsreachTorchThirdPerson, then terrain and vegetation with GuardianStonesToWhiterun. Compare Off, Performance and Native reconstruction while keeping the reflection gloss control fixed. Toggle shadow casting separately from direct lighting. Check moving characters with the two character switches independently. Compare frame times and memory in Tracy after detail streaming settles.

Once FXC compilation finishes at the main menu, **Compiling DX12 pipelines** shows progress for the selected mode. Completed pipelines are reused across cells. Loading a save early can still require preparation in the world. Scene geometry and lighting data are prepared separately.

With the DX12 runtime FSR upscaler active, **Upscaling** offers **FSR automatic exposure** (on by default). Turn it off to set **FSR manual exposure** from 0.125 to 8.0. A value of 1.0 is neutral. This control is independent of illumination reconstruction.

## Illumination controls

Use the **Denoiser** selector separately under **Direct light and shadows**, **Global illumination**, ray-traced **Ambient occlusion** and **Reflections**. Water shares the reflections selector. Screen-space AO samples nearby primary DXR distances and has no reconstruction selector. Used alone, it requests the primary pass and skips material resolution and secondary rays.

| Choice | Direct light and shadows | GI, ray-traced AO and reflections |
| --- | --- | --- |
| Off | Publish this frame's visibility without temporal or spatial filtering | Keep the raw channel. The compositor can still fill missing positions on sparse grids |
| Performance | Estimate bounds from 9 positions, then filter at steps 1, 2 and 4 | One recurrent blur with up to 12 taps on fresh pixels and 4 on settled pixels |
| Native reconstruction | Estimate bounds from 25 positions, then filter at steps 1, 2, 4 and 8 | Two recurrent blurs with up to 24 taps per pass on fresh pixels and 8 on settled pixels |

**Off** leaves the signal enabled. Disable a signal separately to stop its rays. Performance and Native reconstruction both use motion, surface checks and feedback. If GI and AO use different modes they still share one texture. The second pass preserves any Performance channel, and the final pass copies any unfiltered channel from the raw input.

### Reconstruction settings

**History limit** bounds sample age. **History weight** biases accumulation toward older values above 0.50 and toward new values below it. Zero for either setting disables reuse. **Spatial strength** scales the spatial filter. **Minimum normal agreement**, **Relative depth tolerance** and **Edge protection** control which neighbors and reprojected samples can contribute. Reset restores the controls for just the selected signal.

| Signal | Denoiser | Spatial strength | History limit | History weight | Edge protection | Normal agreement | Depth tolerance |
| --- | --- | --- | --- | --- | --- | --- | --- |
| Direct light and shadows | Native reconstruction | 1.00 | 16 | 0.75 | 1.00 | 0.500 | 0.020 |
| Diffuse GI | Native reconstruction | 0.75 | 8 | 1.00 | 1.00 | 0.800 | 0.010 |
| Ray-traced AO | Performance | 2.00 | 32 | 0.80 | 1.00 | 0.500 | 0.050 |
| Reflections | Performance | 2.00 | 2 | 0.90 | 1.00 | 0.690 | 0.035 |

These are the defaults for new settings. Resetting a signal's filter restores its tuning and keeps the selected denoiser. The history limit can be raised to 32 samples for direct light, GI and AO, or 16 for opaque reflections. Water uses at most two samples. Reprojection rejects incompatible surfaces. Moving receivers, changed light, disocclusions and reflection motion can shorten history further. GI analyzes lighting changes in tiles. AO uses its own age and surface checks and can run alone without the tile pass. Reflections follow the projected hit and fall back to surface motion if necessary.

Older presets keep their indirect sampling patterns and custom filter values within the new ranges. Old default filters migrate to the values above. An explicit `direct.denoise=false` selects Off. The old recurrent toggles and diffuse FSR Ray Regeneration selector are retired. FSR upscaling and frame generation are separate.

### Sampling

The shared camera pass traces at the internal render resolution before upscaling. Direct visibility uses that grid. GI, ray-traced AO and reflections each have independent sampling switches.

| Signal | Default settings | Quarter trace | Checkerboard |
| --- | --- | --- | --- |
| Direct light and shadows | On, dominant light and stochastic sampling enabled, one lamp ray per pixel | Full resolution | Off |
| Diffuse GI | On, strength 1.50, distance 8192, offscreen GI on | On | Off |
| Ray-traced AO | Radius 64, strength 1.00 | On | On |
| Reflections | On, strength 1.50, distance 8192, maximum roughness 0.50, offscreen reflections on | Off | On |

Secondary hits trace shadows by default. Distances and radii use game units.

| Quarter trace | Checkerboard | Scheduled positions per signal                  |
| ------------- | ------------ | ----------------------------------------------- |
| Off           | Off          | Every pixel                                     |
| Off           | On           | Alternate pixels, exchanging parity each frame  |
| On            | Off          | One rotating position in each 2×2 block         |
| On            | On           | One rotating position in alternating 2×2 blocks |

With both switches on for one signal, it takes eight frames to visit all positions. Partial blocks at odd edges use the last valid row or column. A scheduled position can still skip work on a camera miss or a nonreflective material. Ray-traced AO shares the diffuse ray wherever the masks overlap.

### Water and opaque reflections

**Trace water reflections** gives visible water priority over the submerged opaque surface for the specular ray. Water shares the reflections grid and denoiser. **Water reflection strength** starts at 0.60 and moves in 0.01 steps. At 0.00 the water reflection is disabled. At 1.00 the flat mirror replaces the diffuse water contribution. Local highlights, sunlight and fog still apply. The model uses procedural wave normals that flatten as the slider approaches 1.00.

Main-view water uses the opaque DXR distance for thickness and refraction when the receiver is available. Uncovered taps, separate planes and underwater views retain their previous depth path. Water skips the two screen-space reflection texture reads in this mode and uses the environment on a ray miss.

The receiver checks up to eight nearby, nearly horizontal water surfaces as well as cell water levels. This covers raised pools and banks in dry cells. The local bounds refresh every 16 frames and on scene resets. Approximate bounds, unregistered surfaces and steep water can still give incorrect coverage. At shorelines, reconstruction can use nearby samples on the same plane when a coarse grid sample lands on an actor or a bank.

Raytraced Illumination uses the positions of up to eight nearby straight or curved ocean wave objects to lift the water surface. The renderer subdivides the water mesh and raises small patches inside those footprints. The displaced water keeps its usual material, reflections and refraction. The separate wave sheets, foam and spray are hidden. Wave amplitude controls the height, and setting **Water reflection strength** to 1.00 flattens the surface. The effect requires a matching water surface at the placement height.

**Reflection glossiness** affects opaque reflections. The default is 0.70. A value of 0.50 preserves the material's gloss. Lower values widen the reflection lobe and higher values sharpen it. Opaque reflection strength is independent of water weight.

**Focus on glossy reflections** starts on. Weak, rough surfaces skip the reflection ray. The compositor checks the full-resolution material again so a neighboring polished surface cannot light a rejected pixel. Strong reflectors keep a wider range of gloss. Turning this option off restores the full material range. **Maximum surface roughness** still limits trace eligibility.

Dynamic workload budgeting uses pre-frame-generation timing to raise the minimum gloss for weak reflectors from 0.60 to at most 0.72 under load. The Dev tab shows the current threshold. This adjustment preserves saved settings, water and the trace grids.

Both filtered modes check isolated bright opaque reflections before accumulation. The check uses the trace grid, neighboring surface guides and the previous reflection. **Soften isolated highlights into a glow** starts on and compresses peaks into a small glow that preserves their color. It also works when the reflection footprint is smaller than a pixel. Water skips this conversion.

### Fire

Raytraced Illumination renders supported campfires, braziers, torches and candles as world-space volumes. Each flame stays anchored to its fuel source as the camera moves. You can pause time and orbit a brazier to see the gaps between curls change and the logs hide parts of the flame.

A single instanced pass runs at the end of world rendering. Each camera ray enters the volume, accumulates light and opacity through a procedural 3D temperature field and stops at the nearer of the volume exit and the opaque scene surface. A valid primary DXR distance clips the flame, with scene depth as a fallback for uncovered pixels. Nearby plumes use up to 56 samples per ray and candles use up to 20. Distant flames use fewer samples. The volume stays outside the DXR acceleration structure. Translucent objects that write no depth cannot block the fire.

Large flames move 1.85 times as fast as before and candles move 1.35 times as fast. Each flame has its own brightness pulse, with a gentler response for candles. The renderer matches flames drawn in the preceding world pass to nearby warm point lights. Those lights flicker on surrounding surfaces, first-person objects and secondary hits in global illumination and reflections. A stationary light keeps flickering when you turn away from the flame, as long as it stays in the scene. Shadow origins and gameplay light levels stay fixed. A fire without a matching light still flickers visibly but adds no light to its surroundings.

Wind bends the plume above the fuel. Rain shortens and cools it when **Wetness Effects** supplies a rain signal. Exterior weather applies across the cell, including under roofs. Interior flames ignore weather. Candles have a narrower, steadier profile. Fire brightness, tint and saturation controls still apply.

The renderer identifies supported stock and EmbersHD layers by texture, palette and mesh names. It groups nearby emitters and draws up to 128 distinct volumes per world pass. It keeps the original effect when a shader or depth buffer is unavailable, the source is unsupported or the batch is full. Smoke, sparks and spell effects keep their own materials.

### Direct light and shadows

**Direct lighting** handles local lamps and the dominant directional light indoors and outdoors. For a comparison with the same lighting and no visibility tests, leave **Direct lighting** enabled and turn **Cast shadows** off. This binds full visibility, skips the direct shadow dispatch and disables shadow rays at secondary hits. GI, reflections and AO remain available. Selecting Off in the denoiser instead shows raw traced shadows.

To isolate a dark duplicate, leave **Direct lighting** and **Cast shadows** on. The two character controls default to on and apply to the player and NPCs, including equipment. Each combination keeps the visible geometry draw for the G-buffer. Eligible armor can skip direct raster lighting when the camera ray sees the character.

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
| Lamp rays per pixel                       | 1       | 1 to 4                                                                                           |
| Lamp size, Size lamps by reach            | 2, on   | Emitter radius in game units. Inverse-square size affects only falloff                           |
| Coloured shadows                          | On      | Glass tints light and other blended surfaces dim it                                              |
| Glowing surfaces light the room, strength | On, 1   | Up to 64 emissive patches act as lamps. Patches beside a placed lamp are skipped                 |
| Contact shadows, length                   | On, 6   | Short contact search in the primary DXR depth buffer                                             |
| Surface detail shadows                    | 1       | Normal-map self-shadowing. Height maps use their own                                              |
| Sun softness                              | 0.5°    | Angular diameter                                                                                 |
| Lamp fixture clearance                    | 32      | Upper limit for ignoring the mesh that holds a lamp. The amount used is measured per lamp        |
| All lamps cast shadows                    | On      | Off keeps shadows only for authored shadow casters                                               |
| Game ambient light                        | 0       | Share of the authored ambient and unshadowed directional light that remains. Requires diffuse GI |

In interiors, sunlight enters a room only through the windows Interior Sun knows, unless **Detect Physical Openings** is on. Then gaps in the walls admit it as well. Window masks from Interior Sun supply the window bars. Rules limited to named meshes do not apply because the ray scene stores no mesh name. Moving glass tints light like fixed glass, unless its material is animated or an actor wears it. Rigid moving objects that glow act as lamps. Glowing parts of actors light the room only through GI. A lamp placed inside solid geometry shines out through that one object if its surface is within 128 units.

## Frame sequence

1. The primary DXR traversal exports signed camera distance for active consumers. Negative distance identifies a moving surface. Zero identifies a miss. With unified direct lighting, this step skips allocating and reconstructing the legacy per-light mask.
2. The direct pass computes lamp and sun visibility from the receiver, filters it according to the direct selector and publishes the visibility and current primitive classification for opaque shading. The unshadowed comparison uses a small constant visibility binding.
3. The deferred pass captures materials, radiance and motion. DX12 supplies direct light for the pixels that skipped raster lighting. A shared DXR dispatch traces GI, reflections and ray-traced AO. The initial traversal determines every origin. Only the diagnostic views compare raster and DXR depth. Screen-space AO reads the primary buffer directly.
4. Reconstruction operates at render resolution. A failed recurrent setup can use the compact filter, and missing guides can fall back to the spatial resolve. GI multiplies the receiving material, AO attenuates ambient light and forward water reads the specular result for its plane.

## DevBench

The DX12 `illumination` query returns settings. The `reconstruction` command accepts a partial object with the same fields. For example, `{"direct":{"enabled":true,"shadows":false},"giMode":1}` enables the unshadowed comparison and Performance GI. The selectors `direct.mode`, `giMode`, `aoMode` and `reflectionMode` accept 0 for Off, 1 for Performance and 2 for Native reconstruction. The matching filter objects are `direct.filter`, `giNative`, `aoNative` and `reflectionNative`.

The `status` query reports `directLighting.replacesShadowMaps`, `directLighting.failed`, `shadowMapDrawsSkipped` and `shadowMapDrawsExecuted`. The last indirect submission reports both filtered modes together in `reconstruction.native` and requested signals routed to a fallback in `reconstruction.fallback`. The bits are GI 1, reflections 2 and AO 256. Off contributes no bits.

## Scene coverage and limits

When a reflected object has a geometry hit but no triangle shading data, the renderer uses its average material, emission and ambient lighting. Current-frame reuse checks the distance and plane of the visible surface. Only static receivers populate the persistent cache. Entries expire after 12 frames and require a matching one-unit cell and a compatible normal. Changes to static geometry or its alpha coverage invalidate the cache. Reconstruction history survives them and rejects mismatched depth and normals per pixel. Offscreen GI samples coarse tiles and fades to averages with distance. Reflections can mix resident detail with the coarse tile. Both paths use the same authored material and emission data. Fine details can disappear. Unsupported or unloaded geometry cannot contribute.

Camera, shadow, GI, AO and reflection rays include the same admitted solids. Terrain, streamed object and tree LOD, grass, actors and movable objects can all block light. Local shadow rays test the segment up to the sampled emitter. Interior and exterior observation can stage missing vertex or index streams from GPU buffers. Readback and publication are asynchronous, so new geometry can take several frames to appear. On a cold start the renderer prioritizes solid blockers ahead of supplemental cutouts and animated vegetation. If memory runs short it can publish the original shadow set first.

Baked cutouts retain their triangle silhouettes. Other cutouts use the same material threshold and 32 by 32 alpha tile in every DXR pass. Opaque parts in a mixed actor mesh remain solid while textures load. Cutouts with missing UVs, unavailable triangle pages or unresolved textures are skipped. Static light guides wait for the alpha lookup to finish and rebuild when static geometry or alpha tiles change. Tracy reports outstanding texture requests in `DX12.Illumination.PendingCutouts`.

Vegetation reuses the mesh BLAS. A separate secondary TLAS is refitted with per-placement transforms sampled from the raster wind and collision inputs. The transform approximates bending between the root and tip. Individual blades and branches may differ from raster animation. Unavailable motion resources fall back to the original scene.

When a player pose is still being skinned, the renderer can defer early traversal until the first consumer. It never waits for the worker. A reused player pose follows the current transform of the same visual root, including its traversal bounds. Changing perspective or replacing the root invalidates that placement. A rejected capture can retain a previous pose only within the existing four-frame lifetime. Limb motion can still lag when skinning falls behind.

Rigid movers can refit their acceleration structure while the instance count remains stable. The renderer reuses unchanged dynamic material records and UV uploads while refreshing geometry bindings. When DX12 work backs up, spare shader compilation workers can help with queued tasks. The scheduler reserves capacity for compilation and stops requesting assistance under load.

### Checking coverage

Select **Raster and DXR coverage** under **Shadow diagnostic overlay** with **All geometry** selected. The view requests full-resolution primary hits. Green indicates agreement, magenta a raster surface missed by DXR, red a DXR hit behind the visible surface and blue a closer or extra DXR hit. Black indicates empty space in both views. The comparison measures camera depth and cannot verify occlusion behind the first surface. Turn the overlay off before timing the frame.

The DX12 `illumination` query reports current settings. The `status` query includes `tlas.pendingInstances` for the initial publication, `tlas.uniqueBlas`, `tlas.blasBytes`, `tlas.tlasBytes`, `tlas.illuminationOnly`, `tlas.illuminationCutouts`, `taskPool.shaderWorkers` and `taskPool.assistedTasks`. In Tracy, `DX12.Illumination.SharedReceiver` reports whether the shadow frame supplied the receiver texture, `DX12.Illumination.Reconstructed` reports the indirect reconstruction mask and `DX12.Characters.MoverRefit` reports mover refits.
