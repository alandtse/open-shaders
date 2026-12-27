# Raytraced Illumination

Select **Raytraced Illumination** in **DX12 Mode** and restart the game. Existing DX12 installations default to **RT Shadows**. The mode requires DXR 1.1 and the matching DXIL and shader sources. It keeps the raster renderer, PBR materials, effects, upscaling and presentation. NativeLLF replaces Light Limit Fix. The new mode also replaces Screen Space GI and Dynamic Cubemaps for the session, preserving their saved settings.

## Frame sequence

1. RT Shadows performs its usual full-resolution primary traversal and direct shadow work. The last slice of the visibility array stores the distance to the receiver. Negative values identify moving receivers. A zero value marks a miss. This slice is reserved only in Raytraced Illumination, including frames with no eligible lights.
2. After the shadow fence, the deferred pass compares the receiver distance with scene depth. Missing or mismatched samples use raster depth. The snapshot also carries normals, gloss, reflectance, lit diffuse color and reconstruction guides.
3. One DXR `DispatchRays` pass traces diffuse and specular rays over a grid at half the internal width and height. The original shadow kernels retain their inline queries, light selection, static guides, visibility reuse and shadow controls. Indirect lighting uses the DXR pipeline exclusively.
4. DX12 reconstructs the indirect signals. The deferred composite waits on the GPU fence and applies the receiver material weights once. Forward water reads the same specular result. Indirect denoising never filters direct shadow visibility.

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

Secondary rays can see terrain, streamed object and tree LOD, grass and cutout foliage outside the original shadow masks. Capture is asynchronous and budgeted, so newly streamed surfaces can take several frames to appear. Moving actors use the existing dynamic scene.

Vegetation reuses the mesh BLAS. A separate secondary TLAS is refitted with per-placement transforms sampled from the raster wind and collision inputs. The transform approximates bending between the root and tip. Individual blades and branches may differ from raster animation. Unavailable motion resources fall back to the original scene.

The DX12 `status` query reports the active mode and the `tlas.illuminationOnly` and `tlas.illuminationCutouts` counts. In Tracy, `DX12.Illumination.SharedReceiver` reports whether a current shadow frame was available. `DX12.Illumination.Regenerated` reports the signals processed by FSR.
