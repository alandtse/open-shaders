# Shader Development Workflow

## Quick Reference

```bash
# Fast shader-only deployment (recommended for dev iteration)
cmake --build build/ALL --target COPY_SHADERS

# Full deployment (DLL + tests + shaders)
cmake --build build/ALL --target DEPLOY_ALL

# Prove an HLSL refactor changed no behavior (compares compiled DXBC vs a git ref)
pwsh tools/verify-shader-refactor.ps1 package/Shaders/Foo.hlsl   # or tools/verify-shader-refactor.sh
```

## Verifying refactors

`tools/verify-shader-refactor.ps1` (bash wrapper: `tools/verify-shader-refactor.sh`)
compiles a shader from a base git ref and from the working tree across the
`VR` × `HDR_OUTPUT` permutations, then compares the compiled bytecode. The base
ref's whole include tree is materialized (via `git archive`), so the base compiles
against base-ref `.hlsli` headers and the working tree against working headers — a
refactor that also edits a shared header is compared correctly, not masked:

- **IDENTICAL** SHA-256 of the `.cso` ⇒ the refactor is a provable no-op (fxc emits
  no timestamps without `/Zi`, so identical source ⇒ identical bytes).
- **DIFFERS** ⇒ it dumps and diffs the `/Fc` assembly so a legitimate-but-non-identical
  change can be reviewed.

Exit codes: `0` all identical, `2` some differ, `1` compile error. Defaults to comparing
the working tree against `merge-base(HEAD, origin/dev)`; pass `-BaseRef <ref>` to override.
Requires `fxc.exe` from the Windows SDK. The permutation sweep is strong evidence, not the
full `shader-validation.yaml` matrix — pass `-Permutations` for exotic define combos.

## Fast iteration, without paying a full shader recompile

### Pick the narrowest build for what you changed

| What changed               | Command                                                                     | Cost                                                       |
| -------------------------- | --------------------------------------------------------------------------- | ---------------------------------------------------------- |
| C++ only, no in-game test  | `cmake --build --preset Dev-Fast`                                           | fastest; never deploys                                     |
| C++, needs an in-game test | build the `CommunityShaders` target under a `*-WITH-AUTO-DEPLOYMENT` preset | DLL+PDB only, via POST_BUILD; does not touch shaders/tests |
| Shader only                | `cmake --build <dir> --target COPY_SHADERS`                                 | content-diffed, no DLL/tests                               |
| Everything (pre-push)      | `cmake --build <dir> --target DEPLOY_ALL`                                   | DLL + shaders + tests                                      |

There is no separate `DEPLOY_DLL` target: building just the `CommunityShaders`
target under an auto-deploy preset already deploys only the DLL/PDB via its own
`POST_BUILD` step, without pulling in `PREPARE_AIO`/`COPY_SHADERS`.

### Shader cache and deployment

- `ShaderCache` uses source/include XXH3 digests, with an mtime fallback for older entries. `Skip Unchanged Shaders` controls that fallback; `File Watcher` reacts to actual writes.
- `cmake/SyncShaderDeploy.cmake` copies changed shader content only; unchanged shaders retain timestamps. Non-shader AIO deployment remains separate.
- A plugin version change alone retains the cache when feature states/versions match; individual shader digests are revalidated and orphaned entries pruned. Feature enable/version changes can invalidate affected entries.

### Branch-swap A/B testing without paying any recompile tax

Changed shader content still requires recompilation. For A/B testing:

- **Prefer a runtime toggle over a branch switch** when comparing a
  feature flag, not a code change: flip it via `openshaders.feature set` /
  devbench with the game closed, or in-menu. Zero files touched.
- **Use a separate build directory (or worktree) per branch** when you
  genuinely need two different branches built: each directory's own
  `git-head.stamp` never changes as long as you don't switch branches
  _inside_ it, so the non-shader wipe never triggers between A/B runs.
  Building from a `.claude/worktrees/`-style path hits Windows `MAX_PATH` on
  FidelityFX's generated permutation headers; `subst` a drive letter to the
  worktree root first.

## Overview

For local deployment configure a preset with `AUTO_PLUGIN_DEPLOYMENT=ON` (for example the local `ALL-WITH-AUTO-DEPLOYMENT` preset) and set `CommunityShadersOutputDir` to the target Data directories. `COPY_SHADERS` stages and deploys changed shaders without the DLL, tests or non-shader assets. `DEPLOY_ALL` builds and deploys everything; `prepare_shaders` stages and validates for CI. For VSCode automatic deployment see [VSCode Setup](vscode-setup.md).

## Incremental shader validation

Incremental validation compiles affected entry points and permutations through the transitive include graph.

### Local

```bash
# Compile only shaders affected by your working-tree changes (vs HEAD)
cmake --build ./build/ALL --target validate_changed

# Override the config (defaults to Flatrim / shader-validation.yaml)
cmake -DVALIDATE_CHANGED_CONFIG=.github/configs/shader-validation-vr.yaml -S . -B build/ALL
cmake --build ./build/ALL --target validate_changed
```

The target stages shaders through `prepare_shaders` and invokes `tools/validate_changed_shaders.py` to map changed sources to the AIO layout.

### CI

PR CI uses the same wrapper. Config, CMake, submodule or unknown shader-path changes force full validation; push/release builds always validate in full. Include scanning ignores preprocessor guards to remain conservative.

## Compile-impact tiers in the Disable at Boot list

The list colors each feature by how much shader compiling a flip causes, from
`SKSE/Plugins/CommunityShaders/FeatureFlipImpact.json`. Release CI generates that
file (`tools/feature-flip-impact.py`, weighted by the run's own compile timings)
and ships it in the package; it is not checked in. A build without the file shows
no tiers.

For local testing, download the `FeatureFlipImpact` (holds the SE and VR tables)
artifacts from a release-build run and join them, or generate your own on Windows
from the validation configs and a `--timing-report` JSON:

```
python tools/feature-flip-impact.py --runtime SE --config .github/configs/shader-validation.yaml --timing shader-compile-timing-SE.json --output package/SKSE/Plugins/CommunityShaders/FeatureFlipImpact.json
python tools/feature-flip-impact.py --merge FeatureFlipImpact-SE.json FeatureFlipImpact-VR.json --output package/SKSE/Plugins/CommunityShaders/FeatureFlipImpact.json
```

The output path is git-ignored.

## Manual Shader Validation Commands

To validate shaders locally using `hlslkit` (external dependency):

```bash
# Install hlslkit
pip install git+https://github.com/alandtse/hlslkit.git

# Prepare shaders for validation (builds shader directory structure)
cmake --build ./build/ALL --target prepare_shaders

# Full shader suite validation
hlslkit-compile --shader-dir build/ALL/aio/Shaders --output-dir build/ShaderCache --config .github/configs/shader-validation.yaml $(python tools/build-shader-cache.py --print-skip-optimization) --max-warnings 0 --suppress-warnings X1519

# VR-specific validation
hlslkit-compile --shader-dir build/ALL/aio/Shaders --output-dir build/ShaderCache --config .github/configs/shader-validation-vr.yaml $(python tools/build-shader-cache.py --print-skip-optimization) --max-warnings 0 --suppress-warnings X1519

# Targeted testing for faster development
# Test specific base shader
hlslkit-compile --shader-dir build/ALL/aio/Shaders/Lighting.hlsl --output-dir build/ShaderCache --config .github/configs/shader-validation.yaml

# Test specific compute shader
hlslkit-compile --shader-dir build/ALL/aio/Shaders/DeferredCompositeCS.hlsl --output-dir build/ShaderCache --config .github/configs/shader-validation.yaml

# Test specific feature directory
hlslkit-compile --shader-dir build/ALL/aio/Shaders/ScreenSpaceGI/ --output-dir build/ShaderCache --config .github/configs/shader-validation.yaml

# Test feature-specific compute shader
hlslkit-compile --shader-dir build/ALL/aio/Shaders/LightLimitFix/ClusterBuildingCS.hlsl --output-dir build/ShaderCache --config .github/configs/shader-validation.yaml

# Generate shader defines from game log (requires OpenShaders.log from game)
hlslkit-generate-defines --log OpenShaders.log

# Scan for buffer conflicts across features
hlslkit-buffer-scan --features-dir features/
```

### Regenerating shader-validation.yaml / shader-validation-vr.yaml

Clear the disk cache, enable Debug/Trace logging, launch to the main menu and let compilation finish. Generate the config from the log; offline validation checks its declared permutations, not all runtime possibilities.

Known coverage gaps: ad hoc Effects11 shaders outside the ShaderCache log format; scene-dependent volumetric lighting shaders (`ISVolumetricLightingBlurHCS`, `BlurVCS`, `GenerateCS`, `RaymarchCS`) and VR's `ISFullScreenVR`. Compare the generated file list with the previous config:

```bash
for config in .github/configs/shader-validation.yaml \
              .github/configs/shader-validation-vr.yaml; do
  diff -u \
    <(git show origin/dev:"$config" | grep -oP '(?<=- file: )\S+' | sort -u) \
    <(grep -oP '(?<=- file: )\S+' "$config" | sort -u) || true
done
```

Do not manually splice generated YAML anchors/entries; investigate new unexplained omissions with gameplay captures.

## Custom CMake Targets

In addition to `COPY_SHADERS` and `DEPLOY_ALL`, the project provides several other specialized build and utility targets:

```bash
# Prepare AIO package structure (automatic with AIO_ZIP_TO_DIST or AUTO_PLUGIN_DEPLOYMENT)
cmake --build ./build/ALL --target PREPARE_AIO

# Prepare shaders only (useful for CI shader validation)
cmake --build ./build/ALL --target prepare_shaders

# Create AIO zip package (when AIO_ZIP_TO_DIST=ON)
cmake --build ./build/ALL --target AIO_ZIP_PACKAGE

# Format all C++ and HLSL code (requires clang-format)
cmake --build ./build/ALL --target FORMAT_CODE

# Generate shader validation configs from game logs (requires PowerShell)
cmake --build ./build/ALL --target generate_shader_configs
```

## Native DX12 shaders

### DXIL (DXC)

Native `.hlsl6` sources compile offline to `.dxil` using [DX12NativeShadow.cmake](../../cmake/DX12NativeShadow.cmake). Keep runtime selection distinct from compiled availability; native-only changes must not invalidate FXC permutations. Format with the pinned ClangFormat hook and compare DXIL for formatter-only changes.

```powershell
cmake -S cmake/native-shaders -B build/native-shader-validation -DNATIVE_SHADOW_DXC="C:/path/to/dxc.exe"
cmake --build build/native-shader-validation --target native_shader_validation
```

This validates the production entry points and profiles with `-WX`.

### FXC (DXBC)

Legacy `.hlsl` shaders retain the existing FXC permutation/cache and HLSLKit validation workflow. DX11 lighting and fog consume native publications through the existing shader contracts; prefer native-side policy changes that preserve those contracts. Never feed `.hlsl6` into FXC. Validate affected FXC permutations and shared includes; compare DXBC for behavior-preserving refactors.
