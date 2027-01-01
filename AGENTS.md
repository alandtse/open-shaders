# AGENTS.md

This file provides guidance to coding agents when working with code in this repository.
Claude Code loads it via the `@../AGENTS.md` import in `.claude/CLAUDE.md`; Copilot and other tools
are pointed here too. This is the single source of agent guidance: keep detail in one place.

Act as an experienced graphics-programming and Skyrim-modding engineer: performance-aware, compatible across SE/AE/VR, and delivering complete working solutions.

## Quick Checklist (Most Violated Rules)

Each rule is stated once, in the section named in brackets.

- **PR title & commits:** Conventional Commits `type(scope): description`, title <= 50 chars, body wrapped to 72, target `dev` (never `main`). Fix a stale title with `gh pr edit <num> --title "..."` (the title becomes the release commit message). [Git & Release]
- **Comments:** 0 lines by default, and at most 2 when the WHY is non-obvious. [Comments]
- **Minimal churn:** touch only the lines the change requires. [Code Quality]
- **No magic numbers:** name every threshold, size and tuning factor, in C++ and HLSL. [Code Quality]
- **DRY:** new, synced and ported code reuses our utilities; search our whole tree first. [Code Quality]
- **Feature boundaries:** treat every other feature as optional; guard each use and never copy its bindings. [Code Quality]
- **D3D naming:** name every D3D11 resource with `Util::SetResourceName` and every D3D12 object with `SetName`. [DirectX Naming]
- **Perf instrumentation:** `CS_GPU_PASS` at every render-pass entry point, including ported code. [Performance]
- **Queued shaders:** new and ported shaders compile through `Util::AsyncShaderSet`, never on the render thread. [Performance]
- **Threads & lifetime:** no thread, process or D3D work at static init, atomic cross-thread settings, stop-token workers, nothing escapes a thread body. [Concurrency & Lifetime]
- **VR maintenance:** keep VR divergence minimal; resolve merge conflicts in favor of keeping VR. [VR]
- **Verify in game:** runtime-affecting changes are verified via devbench on VR plus one flat variant. [Testing]
- **Humans on GitHub:** agents never respond to human reviewers or commenters. [Git & Release]
- **Tests:** test the real code in Catch2; no source-text assertions (except architecture lints), no pasted-slice or Python-compiled `src/` stubs, and every new test is run by a named CI step. [Testing]
- **Git safety & upstream sync:** never force-push shared branches, never hand-create tags or bump the version, merge upstream and never cherry-pick. [Git & Release]
- **Feature versions:** leave the `.ini` `Version` alone in PRs; the release bumps it. [Git & Release]
- **Ready for review:** self-review against this list and put the evidence in the PR body. [Pull Request Requirements]

---

## Fork Identity & Logo Policy

- **Keep as `CommunityShaders` (do not rename the C++ runtime identity, so users can switch to or from upstream without losing settings):** CMake `PROJECT_NAME`, DLL name, `SKSE/Plugins/CommunityShaders/`, the ImGui window ID after `###`, asset paths under `package/Interface/CommunityShaders/`, and HLSL include paths.
- **Use "Open Shaders" for public identity:** in-game menu titles, READMEs/instructions, Nexus filenames, GitHub release names, Welcome/FAQ/About text.
- **Link upstream explicitly** to `community-shaders/skyrim-community-shaders` (Nexus 86492); never to dead `doodlum` paths. Open Shaders' own Nexus is 180419.
- **AIO bundling:**
    - The Nexus upload ships **only** the AIO archive; the per-feature matrix upload is gated on `autoupload = true` in the feature's `.ini` `[Info]` section.
    - Use `aio = true` (with `autoupload = false`) to bundle a third-party feature redistributed with permission.
    - A runtime-core feature (`IsCore()` is `true`) must also carry a `CORE` marker file, or its shaders are left out of the AIO bundle and it ships broken.
    - Partition logic is `feature_in_aio` in `CMakeLists.txt`; for local development set `AIO_INCLUDE_NON_AUTOUPLOAD=ON`.
- **Brand and log names:** `PLUGIN_DISPLAY_NAME` and `PLUGIN_LOG_NAME` in `CMakeLists.txt` surface as `Plugin::DISPLAY_NAME` and `Plugin::LOG_NAME` (log file `OpenShaders.log`); the DLL and SKSE plugin name stay `CommunityShaders`. Use `Plugin::DISPLAY_NAME` in C++ strings and `{brand}` in `T()` defaults, translation values and devbench descriptions, never a literal "Open Shaders".
- **No logo:** `cs-logo.png` is intentionally absent (non-GPL); do not restore upstream assets. Logo draws are null-safe (`IconLoader.cpp`, `Menu.cpp`, `MenuHeaderRenderer`, `HomePageRenderer`).

---

## Comments

- **Default to none.** Write one only when the WHY is non-obvious to a reader of this file and it passes three gates: (1) name the concrete "X changes → Y breaks silently"; (2) it is not derivable from adjacent code, and for a magic number you extract a named constant instead; (3) it is not project common knowledge.
- **A survivor is one sentence, fact + consequence, 2 lines at most** (3-4 only as a rare absolute ceiling). Design rationale, rejected alternatives, calculations, history, "see commit/PR" pointers, and one-off incident or tool names (e.g. "the RenderDoc CTD") go in the PR body. No mid-function tutorials.
- **Describe present code only,** never absent or removed code. Exception: a regression-risk warning naming removed code so it is not restored (e.g. "do not restore `cs-logo.png`").
- **Doxygen** for all public declarations and API methods, especially graphics-related ones; keep it concise.

---

## Code Quality & Architecture

- **No placeholders or dead code:** no TODO/FIXME or incomplete implementations unless explicitly requested for planning, and no unused code, commented-out experiments or debugging leftovers. Code that only a later PR uses goes in that PR.
- **Minimal churn:** do not reformat unrelated code, rename adjacent variables, add or remove stray blank lines, or reorder or relocate existing code (prefer a forward declaration over moving a definition). An unreviewable diff is a violation even when functionally identical. Extracting a helper to satisfy the function-size rule is fine when scoped to the function you are already touching. Moving code to share it (DRY) is not churn.
- **Descriptive naming** that states rendering purpose (`screenSpaceAmbientOcclusion`, `UpdateShadowCascades()`).
- **Single responsibility:** each feature class handles exactly one graphics technique. Split newly authored functions over ~200 lines into helpers; do not refactor an untouched function just to meet the limit.
- **Centralize constants:** thresholds, sizes, tuning factors and UI theme values go in named constants (e.g. `ThemeManager::Constants`) whose name says what the value is for. Shader epsilons come from `package/Shaders/Common/Math.hlsli`; add a named one there if none fits.
- **Data over name checks:** when behavior differs per feature, shader or resource, use a table, template or registry that takes the names as data. Do not add another `if` for one more hardcoded name.
- **Ownership, our objects:** new code holds the COM objects it creates or retains in `winrt::com_ptr` and its own C++ objects in a standard smart pointer, never a raw pointer with a manual `Release()` or `delete`. Check `HRESULT`s with the existing `DX::ThrowIfFailed` or `FAILED()` handling, not a new wrapper.
- **Ownership, engine objects:** Skyrim owns its objects, so a raw `RE::` pointer is correct for borrowed access; never `delete` one or give it to a standard smart pointer. To keep one past the current call, use the engine's own reference where the type has one (`RE::NiPointer`, `RE::BSTSmartPointer`, or an object handle for references and actors); otherwise look it up again or null-check it on each use. Pointer members in `RE::` structs keep the engine's layout.
- **DRY codebase-wide:** before adding a helper, constant, parser, path or math routine, search our `src/Utils/` first, then the rest of `src/`, `tests/cpp` and the shared shaders, by behavior (the APIs, literals and operation), not only by name. Code arriving through an upstream sync or a fork port is not exempt: switch its duplicates to ours. Common homes: `StringUtils.h`, `MathUtils.h`, `FileSystem.h`, `Format.h`, `Serialize.h`, `Game.h`, `D3D.h`, `UI.h`, `EditorIDCache.h`, `magic_enum` (enum names) and `bshoshany-thread-pool`; paths come from the `Util::PathHelpers` functions in `FileSystem.h`. When existing code has to move to be shared, do it in its own `refactor:` PR that merges first and switch every copy. List what was searched and reused in the PR body.
- **Shared accessors:** always use `Util::SetResourceName`, `Util::GetGameSettingValue` and the cached `globals::game::*` pointers (`Globals.h`) instead of `RE::*::GetSingleton()` (e.g. `globals::game::player`); `Globals.cpp` itself calls it to fill that cache. Cached flags such as `globals::game::isVR` live there too.
- **Feature boundaries:** treat every other feature as optional, core included: a non-core feature's files can be missing from a package, and even a core feature can be unloaded at runtime (turned off at boot, missing or mismatched `.ini`, no VR support). Guard each use: `#if defined(X)` around its HLSL include and the code that needs it, and in C++ a `loaded` check whose other branch binds nulls or keeps the path without it. Take its resources through a bind method it owns or through code in `package/Shaders/Common/`, never by copying its register slots or bind list. Central engine files (`Hooks.cpp`, `State.cpp`/`.h`, `Globals.h`) stay feature-agnostic beyond registration (`globals::features`) and generic hook points (`GetActiveConstraints()`, `DrawSettings`, `SetupResources`, `Draw`, `Prepass`); do not add a branch, field or hook wired to one feature's private need. A new interception point is exposed as a virtual any feature can use (see `docs/new-feature-template/`).
- **Scene depth in shaders** goes through the `Common/ReverseZ.hlsli` helpers (convert, compare, reduce, far/near values) so reverse-Z builds stay correct: [Reverse-Z consumers](docs/development/reverse-z-consumers.md).
- **New shared HLSL concerns get their own `.hlsli`** in `package/Shaders/Common/` rather than growing an existing shared header: a broad header makes every consumer's shader validation re-run and risks upstream merge conflicts. This does not mandate splitting existing headers.
- **ImGui:** pair `BeginTable()` with `EndTable()`; use RAII for style changes; use central Theme constants for spacing; reach private methods through callbacks and keep UI state in `Menu`. Pinned imgui 1.92.6 docking: check signatures in the vcpkg-installed `imgui.h`, not older snippets. ImVec2/ImVec4 operators are not enabled (`PCH.h` includes `imgui.h` first), so write arithmetic component-wise.
- **Translation keys:** never end a `TKEY` name in a plural suffix (`_zero`, `_one`, `_two`, `_few`, `_many`, `_other`): Weblate treats it as a plural form and writes the missing sibling into each locale as an empty key absent from `en.json`, which fails the sync check. `tools/extract-i18n.py` rejects such keys; use `_single`, `_else`, `_misc` or similar.
- **Restart-gated config fields:** use `Util::Settings::BootSnapshot` + `kRestartFields` to diff boot-latched vs selected values (drives `Util::Text::RestartNeeded` and MCP/menu introspection; Upscaling is the canary).

---

## DirectX Naming

- Name every D3D11 resource for RenderDoc with `Util::SetResourceName(ptr, "Feature::ResourceDescription")` after raw `device->Create*` calls. Wrappers (`Texture2D`, `Buffer`, `ConstantBuffer` in `Buffer.h`) take the name in the constructor and name their views.
- Use `"Feature::Name"` for the resource and `"Feature::Name SRV"` / `"Feature::Name UAV"` for views. The implementation is in `Utils/D3D.cpp`; never duplicate the GUID or re-implement it inline.
- Name every D3D12 object (committed resources, heaps, queues, fences, pipeline states, descriptor heaps) with `SetName(L"Feature::Name")`, using the same `"Feature::Name"` scheme. D3D12 has no `Util::SetResourceName` overload yet, so call `SetName` directly.

---

## VR & Cross-Platform Policy

- **Non-VR (flatrim: SE/AE) is the primary path;** VR is the minimum divergence necessary. Diverge only for genuinely VR-specific behavior (stereo projection, VR-only resources, different engine data paths), and keep VR branches small and localized rather than working around side effects.
- **C++:** runtime checks on universal binaries; prefer the cached `globals::game::isVR` over `REL::Module::IsVR()` (direct calls only in early-init paths). **HLSL:** `#if defined(VR)` per shader permutation.
- **VR-only files** (compiled exclusively for VR, no SE/AE path, not a fork of an upstream shared file) are exempt only from mirroring non-VR structure; every other rule here still applies to them.
- Multi-runtime member offsets and virtual relocations: [Repository Architecture](docs/development/architecture.md).

---

## Performance & Profiling

- **Pass instrumentation:** wrap every render pass entry point, new or ported, with `CS_GPU_PASS("Feature::Pass")` (RAII `ScopedGpuPass`, `src/GpuPass.h`): it wires the internal profiler, Tracy CPU/GPU zones and RenderDoc/PIX annotation. Never hand-roll `State::BeginPerfEvent`/`EndPerfEvent` or raw `TracyD3D11Zone` at a pass entry. Raw zones are only for sub-dispatches where profiler granularity isn't needed.
- **Ported code:** swap another fork's raw annotations for `CS_GPU_PASS` during the port, not in a follow-up. Give the runtime and fallback dispatch paths of a feature distinct pass names (`Feature::RuntimeDispatch` vs `Feature::HostDispatch`) so they can be A/B'd in Tracy.
- **Queued shaders:** compile every new or ported shader with `Util::AsyncShaderSet` (`src/Utils/AsyncShaderSet.h`), or `Util::LazyShader` for a single shader, and skip the pass until it is ready. `Util::CompileShader` blocks the render thread, and before the first frame that looks like a hung game. Keep the path literal so the release cache includes the shader, and declare defines built at runtime in `tools/build-shader-cache.py`. Details: [Compile new shaders on the queue](docs/development/shader-workflow.md#compile-new-shaders-on-the-queue).
- **Hot-path hooks:** per-draw and per-light callbacks (render-pass hooks, the SCM cull) do their cheap rejects first and take no lock, heap allocation or string formatting until a candidate passes them.
- **Timing code:** new per-frame or hot-path timing uses `QueryPerformanceCounter`, not `std::chrono`.
- **New rendering features** state their GPU and CPU cost in the PR, measured with the feature on and off as described below.
- **Justifying speedups:** a `perf:` PR states a measured number at the PR level, normalized to the frame budget (VR 90fps ≈ 11.1ms, flatrim 60fps ≈ 16.7ms), never a raw wall-clock delta. Measure GPU per-pass cost with Tracy (`-DTRACY_SUPPORT=ON`, server on port 8086). A/B by toggling the feature (menu or devbench `openshaders.feature`) on the same scene, resolution and upscaler. Micro-optimizations that can't be isolated are `refactor:`, not `perf:`.

---

## Concurrency & Lifetime

- **Cross-thread settings:** a setting that a hook, worker or scheduler thread reads while ImGui writes it is a `std::atomic` or a published snapshot, never a plain member.
- **No work at static init:** namespace-scope globals are constructed under the loader lock, so a constructor starts no thread or process and does no file, D3D or engine call. Start workers lazily on first enable (`SetupResources` or the hook that needs them); a disabled feature costs no thread.
- **Workers:** a long-lived worker is an owned `std::jthread` that waits with its `stop_token` (`cv.wait(lock, stop, pred)`), so shutdown cannot miss a wakeup. Short tasks use `bshoshany-thread-pool`. No detached threads, no sleep-polling loops.
- **Thread bodies catch everything:** an exception escaping a thread calls `std::terminate` and kills the game. Catch at the top, log once, and leave the feature in a failed state that reports itself and can be reset.
- **Failure is visible and recoverable:** a swallowed exception or failed initialisation logs once with its reason, and a latched failure has a reset path (device removed, setting toggled). Stale output stays unpublished after a failure.
- **Mailboxes between processes or threads:** requests and replies carry an id that the receiver checks, the request is consumed before it is processed, and every field is validated and bounded.
- **GPU lifetimes:** release anything the GPU may still read only after its fence retires, and treat a `UINT64_MAX` completed value as device removal.

---

## Error Handling & Security

- Features disable cleanly on shader-compile or DirectX failures and fall back to a working render path rather than crashing or corrupting state.
- **Log levels:** `error` for something that failed and stays broken, `warn` for a problem worked around or user content rejected, `info` for one-off status a user or bug report needs (versions, totals, user actions), `debug` for hook installs, per-file and per-feature steps and runtime diagnostics. An expected state, such as an optional file that is absent, is never `warn` or `error`; log a repeating message once (`Util::OnceFlag`, `Util::OnceSet`).
- Validate shader parameters and buffer sizes to avoid GPU driver crashes.
- Validate and bound all external input (settings JSON, child-process replies, archives, NIF data); sanitize paths against traversal.
- A feature that launches an executable or adds a build or runtime dependency (such as a .NET SDK) is off by default, builds without it where possible, and states the new requirement in the PR and the docs.
- **GitHub Actions:** pass user-controlled values (`inputs.*`, branch names, PR titles and bodies) into `run:` steps through `env:`, never by `${{ }}` interpolation into the script.

---

## Testing

- **Verify runtime-affecting changes (UI, features, shader cache) in game via devbench** on **VR plus one flat variant (SE or AE)** before calling them done. A release candidate still gets the full per-edition pass in [release validation](docs/development/release-validation.md). Say in the PR which runtimes ran in game.
- **Standard replays:** use the curated recordings that ship with devbench (`recordings/index.json`) via `record replay` so a before/after run covers the same path (cite the id in the PR). `DragonsreachTorchThirdPerson` is the indoor SE/AE/VR scene for perf and A/B runs (`coc WhiterunDragonsreach`, about 62 s). `GuardianStonesToWhiterun` is the outdoor SE/AE route (about 91 s); it has no VR variant, and outdoor scenes are too large to capture in RenderDoc ([shader-runtime-ab.md](docs/development/shader-runtime-ab.md)).
- **Comparison images come with steps to reproduce them** through devbench, as calls, a `scenario` or a replay id. Change only what is being compared, and list in the PR:
    - commit or build, runtime (and eye for VR), resolution and upscaling mode;
    - cell or worldspace, player position, and any save or mod the scene needs;
    - POV and world FOV, or the free camera's `x, y, z, pitch, yaw`;
    - time of day, time scale, and weather by EditorID or plugin and FormID;
    - non-default feature settings and anything else the effect depends on (wetness, lights, equipment, motion, settle time).
- A new feature or settings surface ships with a devbench action in the same PR. Changing a devbench-exposed tool means updating its `RegisterTool` description and `inputSchema` in the same PR, since `GET /api/tools` and agents trust them.
- **Automated tests:** C++ logic gets a Catch2 test in `tests/cpp` that includes or links the production code; Python tests are for Python tooling only, never for C++ behavior. **Prohibited, and a PR that adds or extends one is rejected:** a Python test that reads `src/` text and asserts on it (architecture lints for repo invariants excepted), that slices `src/` code into a stub program and compiles it (`compile_and_run`, `braced`), or that re-implements the logic under test; and any test no CI step runs. Do not add a test to a module that does this; port the logic to a header or seam and test it in Catch2. Details: [Automated Tests](docs/development/testing.md).
- **Runtime-compiled shaders** (`Util::CompileShader`, standalone queues) are outside the hlslkit config: check them with `python tools/validate-runtime-shaders.py --from-source` (Windows, needs fxc). Defines that C++ adds dynamically, including `VR` and `FRAMEBUFFER`, go in `.github/configs/runtime-shader-variants.json`.
- **Shader refactors:** identical DXBC is a provable no-op (`tools/verify-shader-refactor.ps1`); legitimate op-reordering needs runtime A/B frame diffing (`tools/taa-renderdoc-ab.py`).

---

## Git & Release Invariants

- **PRs target `dev`, never `main`;** never push to a shared branch without explicit OK. `main` must remain an ancestor of `dev`; after a hotfix promotion the workflow auto-rebase-reconciles `dev` (its force-push is the one allowed exception).
- **Hooks:** never bypass commit hooks (`--no-verify`); fix the cause.
- **Commit-type traps:** a build/CI/test change labeled `fix:` burns a patch release (use `build:`/`ci:`/`test:`); a refactor labeled `feat:` forces a minor; an internal perf win is `refactor:`; prefer a specific type over `chore:`.
- **Commit and PR text:** a fix to code introduced earlier on the same unreleased branch is folded into that commit, not a new `fix:`. `#N` is always a real issue or PR reference. Describe the change for a reviewer, not the session (no rebase, conflict or force-push narration). A formatter-only change is its own commit.
- **Humans on GitHub:** an agent does not respond to human reviewers or commenters on PRs or issues: no replies, no resolving their threads, no re-requesting their review, no `@`-mentions. Surface the comment and a drafted reply to the user, who posts it. Replying to and resolving a bot's findings is allowed. Read review bodies as well as threads: "outside diff range" findings have no thread.
- **Never, without explicit user direction:** force-push or rebase `main`, `dev` or `hotfix/*`; create `v*` tags (semantic-release owns them); bump `CMakeLists.txt`'s `VERSION`; PR a feature branch into `main`; run `Release: Semantic Version` on `hotfix/X.Y.x` for the current line (use `ff_target` into `main`).
- **Feature versions:** do not bump an existing feature's `Version` in a PR, even when the feature version audit comment suggests it; that comment is informational and the release workflow applies the bumps. A new feature sets its starting version ([Versioning Convention](docs/development/release-process.md#versioning-convention-enforced-by-toolsfeature_version_auditpy)).
- **Upstream sync:** merge from `community-shaders/skyrim-community-shaders`, never cherry-pick; land sync PRs as merge commits, never squash; verify ancestry with `git merge-base --is-ancestor <upstream-sha> HEAD`; resolve conflicts in favor of keeping VR. The per-commit intent review and the "upstream never tests VR" checks are in the [Upstream Sync Guide](docs/development/upstream-sync.md#conflict-resolution-guidelines).
- Release stages, staging/RC workflows and packaging targets: [Release Process](docs/development/release-process.md).

---

## Pull Request Requirements

These apply to every contributor, with or without an agent. Reviewers check them, so check them first.

- **Self-review the whole diff** against the Quick Checklist and the sections it names before asking for review. If an agent wrote the code, you still have to be able to explain it.
- **State the evidence in the PR body**, for the commit under review:
    - what changed and why;
    - which builds and tests ran, and their result;
    - which runtimes ran in game, on what scene, and which changed paths did not run;
    - for comparison images, the steps to reproduce them ([Testing](#testing));
    - what was searched and reused, and why any near-duplicate stays separate;
    - measured cost for a `perf:` change or a new rendering feature;
    - PRs that must merge first, and known open items.
- **Report gaps plainly.** "Not run on VR" is acceptable in a PR body; leaving it out is not. A later commit that affects a result makes it stale, so rerun it or say so.
- **Resolve every review thread** before merge: fix it, or give the technical reason it does not apply. An agent leaves human threads to its user ([Git & Release](#git--release-invariants)). A bot finding is a claim to verify, not an instruction.
- **Fix the cause.** Hiding a setting, warning, statistic or diagnostic because it is wrong is not a fix for what makes it wrong.

---

## Environment & Build Reference

- **Build:** `./BuildRelease.bat [PRESET_NAME]` (from WSL: `powershell.exe -Command "./BuildRelease.bat [PRESET_NAME]"`). Configure presets in `CMakePresets.json`: `ALL` (default, universal SE/AE/VR), `ALL-VS2022`, `ALL-DEBUG`, `Dev-Fast`, `PR`, `Linux-ClangCL`, `Windows-ClangCL`, `PR-ClangCL`, `ALL-ClangCL` (plus build presets `Dev`, `Debug`, `Package`, `Shaders`).
- **Local presets:** many devs keep a gitignored `CMakeUserPresets.json` (from `CMakeUserPresets.json.template`) with deploy-enabled variants such as `ALL-WITH-AUTO-DEPLOYMENT` (`AUTO_PLUGIN_DEPLOYMENT=ON`, deploys to the local SE/VR `Data` dirs via `CommunityShadersOutputDir`), the preferred preset for a local test deploy. Check for the file before assuming a preset doesn't exist; it isn't in `git grep`.
- **Linux/macOS-host cross-compile** (build-only): `cmake --preset Linux-ClangCL && cmake --build --preset Linux-ClangCL`; see [Linux/macOS Cross-Compile](docs/development/linux-macos-cross-compile.md).
- **clangd:** after configuring `ALL`, `pwsh tools/gen-clangd-db.ps1`.
- **New feature:** start from `docs/new-feature-template/`, inherit `Feature` (`DrawSettings()`, `LoadSettings()`, `SaveSettings()`, rendering hooks), and register in `globals::features`.
- **Fast iteration:** use `Dev-Fast` for C++-only changes, the `CommunityShaders` target alone under a `*-WITH-AUTO-DEPLOYMENT` preset for a DLL-only deploy, `COPY_SHADERS` for shader-only; use a separate build directory or worktree per branch for A/B testing. Details: [Shader Development Workflow](docs/development/shader-workflow.md#fast-iteration-without-paying-a-full-shader-recompile).
- More: [VSCode Setup](docs/development/vscode-setup.md), [Development README](docs/development/README.md), [Shader Development Workflow](docs/development/shader-workflow.md), [In-game A/B Testing](docs/development/shader-runtime-ab.md).

---

## Maintaining This File

- **Update in the same PR,** not a follow-up, when a convention here changes.
- **State each rule once;** the checklist is an index, not a second copy.
- **Audit every 3-6 months:** cut ALL-CAPS bans that restate a capable model's native taste or contradict current practice.
- **Prefer a doc link over inline detail** once a section would exceed ~8 lines.
