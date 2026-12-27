# Raytraced Illumination

Select **Raytraced Illumination** in **DX12 Mode** and restart the game. Existing DX12 installations default to **RT Shadows**. The mode requires DXR 1.1 and the matching DXIL and shader sources. It keeps the raster renderer, PBR materials, effects, upscaling and presentation. NativeLLF replaces Light Limit Fix. The new mode also replaces Screen Space GI and Dynamic Cubemaps for the session, preserving their saved settings.

## Frame sequence

1. RT Shadows performs the full-resolution camera traversal and direct shadow work. It writes the same packed light words as the standalone mode. For active indirect rays, it also writes a separate signed distance at the one pixel per 2 by 2 block used for GI and reflections. Negative distances identify moving surfaces. Zero marks a miss.
2. The deferred pass waits on the existing shadow fence and compares the distance to raster depth. A missing or mismatched hit uses raster depth without a second camera ray. The snapshot also carries normals, gloss, reflectance, lit diffuse color and reconstruction guides.
3. One DXR `DispatchRays` pass traces diffuse and specular rays from the shared receiver grid on the normal direct queue. The original shadow kernels retain their inline queries, priority queue, light selection, static guides, visibility reuse and shadow controls.
4. DX12 reconstructs the indirect signals. The deferred composite waits on the GPU fence and applies the receiver material weights once. Forward water reads the same specular result. Indirect denoising never filters direct shadow visibility.

With no eligible shadow lights, active indirect rays need only the receiver grid. The diagnostic overlay still uses the full viewport. Turning off GI, reflections and ray-traced occlusion skips receiver capture entirely. The screen-space AO option requires no camera ray.

The raster result already includes direct shadows. **Trace shadows at secondary hits** tests light visibility when shading offscreen surfaces. Ambient occlusion affects the raster ambient term. The screen-space option samples nearby depth. Ray-traced occlusion reuses the GI ray or traces a short ray when GI is disabled.

## Indirect lighting controls

The **Illumination** tab controls GI and reflections independently. Both start enabled with Native universal denoising and checkerboarding off. Each signal has its own strength, distance, offscreen coverage and denoiser. The maximum roughness setting limits which opaque surfaces receive reflections.

- **Checkerboard** traces alternating pixels of the signal grid each frame.
- **Native universal** uses motion, depth and surface similarity to reconstruct missing samples and reduce temporal noise.
- **FSR Ray Regeneration** uses the FidelityFX denoiser with motion, material, depth and hit-distance guides. If the provider or dispatch fails, the affected signal uses Native. Ray-traced occlusion always uses Native.
- **Trace water reflections** gives visible water priority over the submerged opaque surface for the specular ray. Water uses the same sampling pattern and filter as opaque reflections. The approximation assumes a locally flat water plane with procedural wave normals.

Smooth surfaces favor the mirror direction. Increasing roughness widens the reflection lobe and reconstruction filter. TruePBR retains its authored material response. Legacy surfaces derive their reflectance from gloss, specular color and environment masks. Painted and projected snow, weather coverage and recognized ice textures drive the procedural winter materials.

## Scene coverage and limits

A depth-matched raster sample takes priority at a secondary hit. Static hits can also use recent cached radiance for up to 12 frames. Offscreen GI uses material averages. Reflections use 32 by 32 texture tiles, with averages for missing UVs or unavailable tile space. Fine details can disappear. Unsupported or unloaded geometry cannot contribute.

On a cold start, the shadow scene can publish before supplemental meshes finish building. The renderer collects the next terrain and vegetation snapshot after the current shadow handoff. Changes confined to those meshes preserve the static shadow guides. Material changes on rigid movers retain their BLAS.

Secondary rays can see terrain, streamed object and tree LOD, grass and cutout foliage outside the original shadow masks. Capture is asynchronous and budgeted, so newly streamed surfaces can take several frames to appear. Moving actors use the existing dynamic scene.

Vegetation reuses the mesh BLAS. A separate secondary TLAS is refitted with per-placement transforms sampled from the raster wind and collision inputs. The transform approximates bending between the root and tip. Individual blades and branches may differ from raster animation. Unavailable motion resources fall back to the original scene.

The DX12 `status` query reports the active mode and the `tlas.illuminationOnly` and `tlas.illuminationCutouts` counts. In Tracy, `DX12.Illumination.SharedReceiver` reports whether the current shadow frame supplied the receiver texture. Individual depth mismatches can still use raster depth. `DX12.Illumination.Regenerated` reports the signals processed by FSR.
