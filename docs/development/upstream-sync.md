# Upstream Sync

How Open Shaders stays current with upstream `community-shaders/skyrim-community-shaders` without losing the fork-specific CI policy, branding, and feature setup.

## Mechanism

Upstream syncs land as **merge commits** on `dev`, never as rebases, and **always through a reviewed PR — never a direct push to `dev`**, even for a maintainer with bypass permissions on the `dev` ruleset. The scheduled `Maint: Sync upstream/dev` workflow runs a three-way merge of `upstream/dev` into a `sync/upstream-dev-<date>` branch and opens a PR against `dev`; it does not push to `dev` itself. Two pieces make the merge itself safe:

1. **`.gitattributes` with `merge=ours` entries** for every file the fork owns end-to-end (CI workflows, `.releaserc.js`, README). During the merge, git's `ours` driver keeps the fork's version of those paths verbatim — upstream's changes to them are discarded without surfacing as conflicts.
2. **The `ours` merge driver itself** must be defined locally. `merge=ours` in `.gitattributes` _references_ a driver but doesn't define one. The sync workflow defines it as a no-op (`git config merge.ours.driver true`). **Local contributors who run the merge by hand must run the same command once per clone** — see [Setup](#setup-once-per-clone) below.

## Why merge, not rebase

We previously used `git rebase upstream/dev`. It silently regressed fork-owned files on every sync. The mechanism: upstream cherry-picks one of our fork commits → we rebase later → git detects the duplicate via patch-id and skips our commit as "already applied" → an upstream follow-up that deletes or edits the same file then applies cleanly. End result: the fork loses content with zero merge conflicts and zero log noise. The rebase reports success.

A 3-way merge consults both sides at every path independently of patch-id. Our `merge=ours` driver fires for fork-owned paths; everything else gets a real 3-way merge. Either a clean result or a visible conflict — nothing silent.

See `.gitattributes` for the current fork-owned list. When a file should join or leave that list, update both the attributes and the comment block above the list explaining why.

## Sync checklist

Work in this order. The PR body records the result of every step, including the ones that were not run.

1. Read the incoming commits for intent and list any that conflict with a decision the fork already made (rules 8 and 22). Settle those with the maintainer before merging.
2. Merge the pinned upstream SHA with no strategy option and resolve each hunk by hand ([Commit structure](#commit-structure-for-a-conflicted-sync)).
3. Check for losses in both directions and for stale leftovers (rules 7, 13 and 19), then restore what was lost (rules 10, 11 and 14).
4. Check the incoming code itself: VR ([VR checks](#vr-checks-after-a-sync), rule 9), reuse (rule 18), engine values driven twice (rule 23), Nexus flags (rule 17) and shader early returns (rule 20).
5. Build `ALL`, build `Linux-ClangCL` (rules 15 and 16), and run the C++ and Python tests.
6. Run the result in game on VR and one flat variant (rule 6), and write down what did not run. Do this before step 3 when the sync touches the files rule 6 names.
7. Put upstream's own bugs on a follow-up list, not in the sync (rule 21).
8. Merge with "Create a merge commit", then verify ancestry (rule 3).

## Setup (once per clone)

```bash
git config merge.ours.driver true
```

That's it. The `ours` driver is intentionally not built into git (for security — driver definitions can run arbitrary commands), so each clone declares it locally. The sync CI does this in its own setup step.

If you've already run an upstream merge without this config, git would have raised an "unknown merge driver 'ours'" warning and used the default 3-way merge for those files, potentially producing surprising conflicts in fork-owned paths. Re-run with the driver configured and the conflicts disappear.

## Running a sync manually

```bash
# Make sure local dev matches origin/dev before merging upstream.
# A stale local dev would produce a PR based on an out-of-date branch
# or have you re-resolving conflicts already resolved by a prior run.
git fetch origin dev
git fetch upstream dev
# Pin the tip so a later fetch cannot change what this sync merges or reports.
UPSTREAM=$(git rev-parse upstream/dev)
BRANCH="sync/upstream-dev-$(date +%Y%m%d)"
git switch -c "$BRANCH" origin/dev

git merge --no-ff --no-edit \
    -m "chore(sync): merge upstream/dev as of $(git rev-parse --short "$UPSTREAM")" \
    "$UPSTREAM"
# On conflicts (in non-fork-owned paths once the ours driver is configured --
# see .gitattributes and Setup, above; an unconfigured driver produces
# conflicts in fork-owned paths too): resolve each hunk by hand, never with
# -X theirs/-X ours or checkout --theirs/--ours.
# See "Commit structure for a conflicted sync" below for the per-hunk process
# and what to record. Then:
git add <resolved-files>
# The merge can change .pre-commit-config.yaml. Installing its hooks during the
# commit can overwrite the merge index, so install them before committing.
pre-commit install-hooks
git commit --no-edit
git push origin "$BRANCH"
gh pr create -R alandtse/open-shaders --base dev \
    --title "chore(sync): merge upstream/dev as of $(git rev-parse --short "$UPSTREAM")" \
    --body-file <file>  # the results of the sync checklist
```

For a clean sync, record the per-commit outcomes from the conflict guidelines in the merge commit body by rewriting its message before pushing (`git commit --amend`).

**Never push the merge straight to `dev`**, and never use an admin/PAT bypass of the `dev` ruleset to skip the PR — this applies even to a trivial, conflict-free sync. Merge the PR with **"Create a merge commit"** (never squash, never rebase-merge — either would break the ancestry a future sync's 3-way merge depends on; see [Commit structure](#commit-structure-for-a-conflicted-sync)).

The scheduled workflow opens this PR automatically every Monday 08:00 UTC. Manual dispatch via `gh workflow run "Maint: Sync upstream/dev"` is available for urgent syncs and accepts a `dry_run` flag (fetches and merges locally in the runner, but skips pushing the branch/opening the PR).

## Versioning and changelog interaction

The merge commit's message is `chore(sync): merge upstream/dev as of <sha>`. semantic-release sees it as a `chore` and doesn't release on the commit itself.

**Release analysis walks `--first-parent` only** (`tools/release-first-parent-plugin.js`, wired in as the `commitAnalyzer`/`generateNotes` plugin in `.releaserc.js`), not semantic-release's default full-history DAG walk. A sync's second-parent commits — upstream's own history, potentially thousands of commits after a rewrite, or the 40-60 commits a normal weekly gap brings in — are never inspected for version bumps or changelog entries; the merge itself is the only node the analyzer sees, and as a `chore` it contributes neither. This was introduced to fix a real incident (a single upstream history rewrite made one sync's range include ~2700 already-shipped commits, corrupting both the changelog and the computed bump), and it applies uniformly to every sync since, not just that one.

**The consequence worth knowing:** an upstream `feat:`/`fix:` that arrives purely via a sync merge does **not**, on its own, bump our version or appear in our changelog — a change from this doc's earlier stated design ("the fork's version reflects everything actually shipped, including upstream fixes that arrived via merge"), which described pre-`--first-parent` behavior and is no longer accurate. If a sync's tail commit or its own follow-up work carries a `fix:`/`feat:` on our own first-parent line, that still bumps normally; the upstream content merged alongside it does not add to or reduce that bump. Restoring "upstream fixes count toward our version" would mean walking the second-parent range too, scoped to genuinely new commits and deduped by patch-id against first-parent history — a bigger, riskier change to the release pipeline, not done.

**GitHub's PR "Commits" tab is unaffected by any of this** — it lists the full second-parent history regardless of what the release pipeline analyzes, since that's inherent to what a real merge is. A large commit count there (including upstream's own cherry-picked duplicates of content already in our history under a different SHA — common, since both forks pull from the same PRs) is normal and not a sign the sync did anything wrong; the reviewable surface is the PR's Files changed tab.

## When the workflow halts

A real conflict (in a file _not_ on the fork-owned list) means upstream and the fork have both meaningfully changed the same code. Examples we'd expect:

- Both forks bump the same feature INI version.
- We add a method to a class upstream also modified.
- We rename a function upstream also renamed.

The workflow `git merge --abort`s, posts the conflicted file list to the workflow summary, and exits non-zero. Resolution is manual: clone, run the same merge locally, resolve, push the branch, and open the PR (see [Running a sync manually](#running-a-sync-manually)).

### Conflict Resolution Guidelines

> Alpha and Beta features start disabled by default unless their feature INI sets `EnableAtBoot = True`. Core status is independent of this choice. Keep the prebuilt shader cache profile aligned with the runtime boot defaults during upstream syncs.

1. **Resolve conflicts favoring the fork's side by default** (this fork is the VR maintainer) — see [Commit structure](#commit-structure-for-a-conflicted-sync) for the per-hunk process this now runs through. This is a _strategy default for hunks git can't merge automatically_, distinct from `.gitattributes`' `merge=ours` driver (see Mechanism, above), which protects specific whole files that never reach a hunk-level decision at all. Typical hunk conflicts are unlisted CI workflows or feature `.ini` `[Info]` versions, where keeping ours is almost always right; still check per rule 8 whether upstream's side also fixes something real. (Whole-file `merge=ours` would be the wrong tool here even for a fork-feeling file like a version-bumped `.ini` — it would silently drop any new key upstream adds alongside that bump, which is exactly the class of loss this document exists to prevent.)
2. If upstream ships a VR removal, revert it and keep VR.
3. **Verify ancestry after landing:** `git merge-base --is-ancestor <upstream-sha> HEAD` must pass for each adopted upstream commit.
4. **`CSEditor` vs `SceneSelector`:** this fork split weather-editor UI/logic out of `CSEditor` into its own `Features/SceneSelector` class; upstream never made that split and still lands weather-lock/weather-editor changes directly in `CSEditor.cpp`/`.h`. Taking upstream's side of a `CSEditor` conflict wholesale (e.g. re-adding `WeatherDetailsWindowSettings`, `DrawSettings()`, `PostPostLoad()`) reintroduces state this fork already owns on `SceneSelector`, producing undefined-symbol compile errors. Redirect any new feature-owning override to `SceneSelector` instead; generic engine-level hooks (e.g. `EditorWindow::InstallWeatherLockHooks()`/`MaintainWeatherLock()`) can stay called from either side. Verify with `grep -rn "WeatherDetailsWindowSettings\|SceneSelector" src/Features/CSEditor.*` (expect no matches) plus a clean `BuildRelease.bat Dev-Fast` link.

5. **Incompatible-DLL blocklist:** upstream keeps this list inline in `src/XSEPlugin.cpp`; this fork moved it to `src/Compatibility.h` so each entry can carry a user-facing reason. An upstream `chore: block <mod>` commit conflicts on the removed array — translate the new entry into `Compatibility.h` rather than restoring the array, or the block silently stops applying. Verify with `grep -c "Data/SKSE/Plugins" src/Compatibility.h` against the upstream array length.
6. **Run a shader-touching sync in game; a diff audit is not enough.** Fork code and upstream code can each be intact and still disagree once combined (for example a C++ constant-buffer binding against a different HLSL register layout), and only the rendered frame shows it.
    - For any change under `package/Shaders/`, look at the affected feature in game, including transitions the change reaches (resize, loading screen, menu open/close).
    - For `src/Features/Upscaling/`, `src/ShaderCache.*` or `src/Hooks.cpp`, do this as soon as the sync builds, before the loss passes.
    - Move, look up and down, and change area and weather while the effect is on. Still images and a headset on the null driver cannot show an effect that wrongly follows the camera.
    - List in the PR body every changed path that never ran, per runtime. Loading a save does not exercise a feature that was off.
7. **Run a fork-loss pass and an upstream-loss pass, each over every changed file.** The first looks for fork content missing from the result, the second for upstream content or intent. Give each reviewer rule 13's flagged lines plus the full `git diff <fork-pre-sync>..<HEAD> --stat` list, and treat any file its report does not name as unreviewed. The PR body states that both ran, how many files each covered and what they found.

8. **Review every upstream commit for intent, not just the conflicted hunks.** Read each commit and its PR (`git log --format='%h %s%n%b' <merge-base>..upstream/dev`, `gh pr view <n> --repo community-shaders/skyrim-community-shaders`) and decide what problem it fixes and whether our code has it too.
    - Include clean merges and files the fork has renamed, reimplemented or split (`CSEditor` vs `SceneSelector`, `Compatibility.h`, the `BackgroundBlur` retained buffers).
    - Fork identity stays (branding, CI policy, deliberate exclusions like the landscape tree directory), but never drop an upstream fix because our side "already differs": port its intent, or write down why ours already covers it.
    - Judge each fix in a bundled commit separately.
    - Record each outcome (ported, adapted, dropped) in the merge commit body, amending it before the push. The tail commit body covers only its own adaptations.

9. **Upstream never tests VR, so a clean (non-conflicting) sync can still silently break it.** After landing, scan the sync's own diff for new runtime-version gating (`REL::Module::IsAE()`/`IsAtLeast(...)`, new "legacy compatibility" layers) and ask for each one whether VR needs it too. A 2-arg `RelocationID(se, ae)` is the correct, preferred pattern for a function VR can share: once its address is registered in `skyrim_vr_address_library`'s `database.csv`, VR resolves it with no C++ change, so the constructor itself is not a red flag. The real risks are a runtime or version gate (for example a flat-runtime-only helper) that silently keeps VR from reaching an otherwise correct call, and an id with no VR row in `database.csv`, which is a fatal plugin-load abort on VR rather than a graceful skip (confirmed live: addresslib id `69180` from a clean sync had no VR row, hard-crashing SkyrimVR on ordinary gameplay — `skyrim_vr_address_library` PR #229). Check both.

10. **Restore the whole fix, not the flagged line.** When fork content is missing, find the commit that added it (`git log -S'<removed text>'`), read its message, and confirm every site it touched is still present.
11. **Check that a replacement covers what it replaced.** When the merge swaps a fork counter, predicate or invariant for an upstream equivalent, compare what each one counts, what feeds it and what set it draws from. A plausible comment on the new code is not evidence.
12. **Review your own adaptations like any other change.** Before adding a variable or mechanism to fix a build break, check whether the enclosing function already holds an equivalent value.
    - If a port drops or changes upstream code that saves, restores or clears state, name what does that job in ours, or keep it.
    - If a port moves a register or resource slot, list everything else that uses the new slot in that stage, the engine included.
13. **Verify mechanically that every fork-added line survived.** For each file the merge touched (`git diff --name-only <pre-sync>..HEAD`):
    ```bash
    git diff $(git merge-base <pre-sync> upstream/dev) <pre-sync> -- <file>              # fork's own + lines before this sync
    git show HEAD:<file>                                                                 # the file's actual current content
    git diff $(git merge-base <pre-sync> upstream/dev) upstream/dev -- <file>            # what upstream itself changed/deleted
    ```
    - A fork `+` line is a suspected loss when it is absent from the current file and is not a `-` line in the third diff (upstream deleted it).
    - Check the line itself in the file, not a diff of `HEAD` against `upstream/dev` and not a name that also appears elsewhere. Skip punctuation and boilerplate.
    - Run the same check for upstream's `+` lines, skipping what the fork deliberately does not take.
    - Record each real flag in the merge commit body as a restoration or a stated reason.
    - Do not replay the fork's whole history; that flags thousands of lines.
14. **Judge a removal by the problem it solved.** Before calling removed code a loss, or clearing it, find the commit that added it (`git log -S"<distinctive token>" --oneline -- <file>`) and check whether the result still solves that problem, possibly by another mechanism. "Not currently used" is not a reason to clear it.
15. **Build every fork-only preset, even after a clean merge.** Upstream code can assume targets or flags that a fork preset turns off (`Linux-ClangCL` disables `FFX_FI`/`FFX_OF`), and no diff pass catches that. Guard such uses with `if(TARGET ...)`.
16. **Verify `Linux-ClangCL` with `cmake --build`, not just the configure step.** Configure compiles none of our C++, so it misses clang-cl differences such as an ambiguous `float2 = { ... }` assignment.
17. **Never upload a feature to Nexus on its own; the fork publishes one AIO on its main page.** An incoming or new feature `.ini` keeps its `[Nexus]` page info, but must set `autoupload = false` and `aio = true` so the feature is bundled in the AIO and never uploaded. A feature that has its own upstream Nexus page is also marked `Beta = True`, so users opt in and the fork does not pre-empt upstream's release; drop `Beta` once upstream has officially released the feature. Feature versions are the fork's own line: never copy upstream's number and do not bump ours in the sync, because the release workflow applies the bumps. Only a feature new to the fork starts at upstream's.
18. **Incoming code does not get a DRY exemption.** Check the helpers, constants and parsers a sync adds against our own tree, starting with `src/Utils/` ([AGENTS.md](../../AGENTS.md#code-quality--architecture)), including in cleanly merged files. Switch duplicates to ours in the tail commit; if existing code has to move to be shared, land that `refactor:` PR first.
19. **Look for stale leftovers, not only losses.** An old fork fragment kept next to its upstream replacement runs the work twice, and rules 7 and 13 do not see it. For every file both sides changed since the merge base, compare the result with upstream's version and justify each remaining difference as intended fork divergence:
    ```bash
    BASE=$(git merge-base <pre-sync> <upstream-sha>)
    comm -12 <(git diff --name-only $BASE <pre-sync> | sort) <(git diff --name-only $BASE <upstream-sha> | sort)
    git diff <upstream-sha> HEAD -- <file>
    ```
20. **Check incoming shader functions for early returns.** Compile the changed shaders with fxc before pushing. It reports X4000 for some functions that return from inside a branch, and shader validation accepts no new warnings; assign one result and return once at the end.
21. **Leave upstream's own bugs out of the sync.** Fix them in separate PRs afterwards. List each one in the sync PR and say which must be fixed before the next release.
22. **Raise upstream changes that reverse a fork decision before merging them.** Name the commit, the earlier decision and the trade-off, and ask the maintainer; do not settle it silently in either direction.
23. **Check whether two features now drive the same engine value.** For each incoming hook or write to an engine field, search our tree for other hooks and writes on it, and decide which one acts when both features are on. Each side can be intact, so no diff pass shows it.

### Commit structure for a conflicted sync

**Never resolve a sync's conflicts with `-X theirs`, `-X ours`, or `git checkout --theirs/--ours <file>`.** `-X theirs`/`-X ours` auto-resolve every _conflicting_ hunk toward one side (non-conflicting changes from both sides still merge normally, per git's own semantics); `git checkout --theirs/--ours <file>` goes further and replaces the whole unmerged file with one side regardless. Both let a real conflict close with no visible marker and no `--diff-filter=U` entry — and on this fork, that has cost real fork content: a hunk auto-resolved this way leaves no trace, so a later review pass has to rediscover the loss from scratch instead of ever seeing it as a conflict in the first place. (An automated job that hits any conflict at all already aborts and hands off to manual resolution — see [When the workflow halts](#when-the-workflow-halts) — so this only affects the manual path, not the weekly unattended run.)

Merge with no strategy option instead, and resolve what's left by hand, one hunk at a time:

1. Before resolving anything, capture the unresolved state — attach `git diff > conflicts.patch` to the PR description or an initial PR comment (it isn't committed, so it has nowhere else to persist), or just paste the conflicted-file list (`git diff --name-only --diff-filter=U`) directly into the PR description. Either way, capture it before rerere or manual resolution touches anything: a rerere replay drops a hunk out of the unmerged list the moment it applies.
2. For each conflicting hunk, default to keeping the fork's side (rule 1), then decide per rule 8 whether upstream's change also needs porting onto our implementation. This is file-granularity rule 1 applied per hunk, not a new policy.
3. In the merge commit body (rule 8's default location for this), list every conflicting hunk as `file:function -> kept fork / took upstream / combined`, with the reason. This list — not "does the tree look like a clean upstream snapshot" — is the audit trail the next sync reads; conflicts tend to recur in the same spots, so the prior merge commit's list tells you where to expect them.
4. A separate tail commit (`fix(sync): re-apply fork divergences for <ref>`, or similar) is for adaptation work **outside** the conflicting hunks only: build breaks a clean merge introduced, renames, relocations, and other semantic follow-through. Rule 12 applies to it just as much as to the merge itself. A trivial sync with no such follow-through doesn't need one.

The merge's second parent must still be the real upstream ref — this is not a cherry-pick/replay of upstream's commits plus one extra, which rewrites SHAs and breaks ancestry the same way squashing does.

**Extract fork logic out of functions upstream owns wholesale, don't just keep re-patching it back in.** When a sync's conflict shows fork-only logic living inside a function or file upstream keeps rewriting from scratch, consider pulling that logic into its own fork-owned symbol, header, or translation unit in the same PR — scoped to the file already being touched; this doesn't license a drive-by refactor of code the sync doesn't otherwise need to change. A future upstream rewrite of the original site then produces a visible conflict on the extraction point instead of a silent deletion of logic riding inside code upstream no longer recognizes as containing anything fork-specific. Treat this as expected, not optional, once a step-3 decision table shows the same function landing on "kept fork" two syncs in a row — that recurrence is the pattern this guidance exists for, not a one-off judgment call. `src/Compatibility.h` (rule 5) is the working precedent: upstream's inline incompatible-DLL array became its own fork-owned file specifically because upstream kept touching it on every sync. `ShaderCache`'s disk-cache rollback/partial-invalidation subsystem is the next candidate with the same shape.

If you do recurring syncs, enabling `git rerere` is worth the one-time setup — it caches each conflict resolution and replays it the next time the same hunks conflict. Per-clone setting, not repo-wide:

```bash
git config rerere.enabled true
```

Deliberately not `rerere.autoupdate true`: autoupdate both replays a cached resolution _and_ stages it, which drops the hunk out of `git diff --diff-filter=U` before anyone sees it as a conflict — the same silent-loss shape `-X theirs` caused, just cached instead of blanket. With plain `rerere.enabled`, a replay lands in the working tree unstaged, so it still needs an explicit `git add` and still gets a row in step 3's decision table (tag it e.g. "kept fork (rerere replay)").

Caches live in `.git/rr-cache/` and aren't pushed, so each maintainer builds their own. CI runners start with empty caches every run and benefit nothing from rerere — only the maintainers doing the merges locally see the time savings.

## VR checks after a sync

Upstream writes new code against the flat game, and a clean merge brings it in unchanged. Before merging the sync PR, search the incoming diff for the five patterns that break VR:

- `graphicsState->screenWidth` / `screenHeight`: in VR these are the desktop preview window, not the headset target. Size a pass from the dimensions of its own input or output target. `globals::state->screenSize` is the full target in most passes, but under PerfMode it is the render resolution, so upscaler output sizes come from the display size instead. `Util::EyeWidth()` gives one eye of the chosen target.
- A hand-rolled `isVR ? 2 : 1` or `/ 2` for eye math: use `Util::EyeCount()` and `Util::EyeWidth()`. The lint only matches the ternary forms, so review a manual `/ 2` by hand.
- `GetRuntimeData()` on `RendererShadowState`, `NiCamera`, `PlayerCamera` or `ImageSpaceManager` with no VR branch: VR lays these out differently (`NiCamera`, `PlayerCamera` and `ImageSpaceManager` put the flat data at offset 0), so the flat read lands on other fields. Use `GET_INSTANCE_MEMBER` or an `isVR ? GetVRRuntimeData() : GetRuntimeData()` branch. Other classes with a `GetVRRuntimeData()` (`BSShadowLight`, `BSShaderAccumulator`) are not linted; check their new reads by hand.
- A bound against `RE::RENDER_TARGETS::kTOTAL` or `RE::RENDER_TARGETS_DEPTHSTENCIL::kTOTAL`: VR has more targets, and the VR sun shadow passes use depth targets 17 and 18, so the bound rejects them. Use `Util::GetRenderTargetCount()` or `Util::GetDepthStencilCount()`. A comparison for equality is fine.
- A constant buffer left bound in a slot the engine tracks: VR records vertex slots 0-2 and 7-11 and pixel slots 0 and 2 in `RendererShadowState` and skips the bind when its record matches. Restore the previous buffer after the draw, or clear the record.

Also check any new screen-space rect, viewport or dispatch size: a rect projected with one view-projection matrix is only valid for that eye, so it needs one pass per eye with the eye index.

Add each new shader define to `.github/configs/shader-validation-vr.yaml` wherever `shader-validation.yaml` has it. CI compiles only the listed combinations, so a missing define means its VR code is never compiled.

`tests/test_architecture_lints.py` fails the sync PR on the preview-window size reads, the ternary eye-count forms, unbranched flat reads on those four classes and `kTOTAL` render-target bounds. A VR frame with the changed feature on is still the proof for sizing code; see [VR eye handling](vr-eye-handling.md).

## Inspecting what a sync did

Each sync workflow run leaves a summary on the run page with:

- Upstream tip SHA
- `git diff --stat` of files changed
- `git log --oneline` of commits brought in

The PR itself is the primary review surface — read its diff and description before approving/merging, same as any other PR.

For deeper inspection after the PR is merged:

```bash
# all changes since the last sync merge
git log --first-parent --merges --grep='chore(sync)' -1   # find the merge commit
git diff <merge-commit>~1..<merge-commit>                  # changes the merge introduced
```
