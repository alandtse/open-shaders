# Lighting Shader Extension Points

## Raster lighting extensions

- Claim descriptor bits and constant-buffer slots in [LightingBudget.h](../../src/LightingBudget.h); its static assertions enforce descriptor ownership. Bit 29 belongs to the technique index.
- Prefer runtime flags/scalars in `ExtraFeatureDescriptor` and `PermutationCB` (b4) over additional permutations or per-draw binds.
- For a distinct compiled variant, use `Feature::GetLightingVariantFlag()`, `GetLightingVariantDefine()` and `GenerateShaderPermutations`. The feature owns variant selection and restores the previous shader in its geometry hooks; central hooks stay feature-agnostic.
- Pass-aware selection happens in `SetupGeometry`; shader lookup and technique entry cannot choose per-draw variants without a render pass. Reject engine-invalid technique combinations.
- Detail Maps uses the feature-owned variant, `PerDrawFeatureData` and its own SRV. Existing Skin, LinearLighting and FurShells retain their bindings.

Verify resource bindings with FXC reflection for affected VS/PS and flat/VR permutations; descriptor ownership assertions alone cannot prove binding compatibility. Compare unaffected DXBC and validate in game with devbench.

## Native DX12 lighting

### CPU, scene geometry and acceleration

A dedicated, lazy DX12 pool separates native CPU work from shader compilation and reduces render-thread contention. Bounded lanes process owned snapshots; engine acquisition remains on its valid thread. Prepared and observed rigid meshes feed the static BLAS/TLAS; character skinning and rigid movers use separate acceleration. Static BLAS compaction follows initial TLAS publication and respects memory budgets. Scope changes invalidate stale work; retire GPU resources by fence.

Sources: [scheduler](../../src/Features/DX12/DX12TaskScheduler.h), [resources](../../src/Features/DX12/DX12Resources.h), [acceleration](../../src/Features/DX12/DX12NativeAcceleration.cpp), [character casters](../../src/Features/DX12/DX12NativeCharacterCasters.h).

### NativeLLF and surface shadows

NativeLLF replaces baseline LLF when native DX12 is enabled at boot; DX11 retains its lighting ABI. Native tasks reconcile and consolidate emitters into immutable ordered inventories with reusable world-space cluster membership. Primary camera DXR intersections supply receivers for per-light occlusion against static and character/mover acceleration; DX11 consumes packed visibility matching the frame and inventory revision, joining pending submission and the interop fence only as needed. Native DX12 off retains upstream LLF/SCM.

Sources: [NativeLLF](../../src/Features/NativeLLF/NativeLLF.h), [DX11 delivery](../../src/Features/NativeLLF/NativeLightRenderer.cpp), [surface trace](../../src/Features/DX12/DX12NativeShadowTrace.cpp).

### Consumer scope

NativeLLF is exclusive to Lighting shaders. Water, effects, particles and fog use their existing non-LLF paths; only baseline LLF provides local volumetric lighting. Native Lighting samples the shared atmosphere when available and otherwise uses vanilla fog.

## Shared clustered lighting

- `Utils/ClusteredLightData.h` owns the baseline light records and constant-buffer ABI; the existing HLSL layouts remain unchanged.
- `Utils/ClusteredLightGeometry` owns engine geometry callbacks, and `Utils/ActiveClusteredLighting` supplies the active lighting constants and resource views to consumers.
- `Utils/ParticleLightPipeline` and `Utils/PlacedLightIntensity` own particle-light processing and placed-light classification respectively; baseline Light Limit Fix is the sole lighting owner.
- Render-stage callbacks in `Feature` are opt-in and cached; loading-menu callbacks must not mutate render-thread-owned state. Depth-prepass notification is flat-runtime only; opt in before hook installation.
- `GraphicsInterop` owns the existing frame-generation shared texture wrapper; fence and device ownership remain unchanged.
