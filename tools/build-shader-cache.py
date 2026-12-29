#!/usr/bin/env python3
"""Build a distributable prebuilt shader disk cache (issue #148).

Produces the exact layout the runtime consumes at <GameData>/Data/ShaderCache/:
  ShaderCache/<ShaderName>/<descriptor:HEX>.{pso,vso,cso}   (raw DXBC)
  ShaderCache/Info.ini                                      (validation manifest)
  ShaderCache/Manifest.json                                 (content-digest manifest)

Pipeline per runtime (SE and VR):
  1. Stage the merged shader tree (package/Shaders + the profile's features),
     mirroring the deployed Data/Shaders layout the game compiles against.
  2. hlslkit-compile with RELEASE-PARITY flags (--strip-debug-defines,
     --optimization-level 3, /Od for SKIPPED_OPTIMIZATION_STAGES) over the
     game-log-derived validation config. The
     validation configs' own D3DCOMPILE_DEBUG/SKIP_OPTIMIZATION pseudo-defines
     are stripped by --strip-debug-defines; without /O3 the blobs would not
     match what the runtime produces for users.
  3. Write Info.ini: [Cache] PluginVersion plus one section per staged feature
     ini (Enabled=true, Version from the ini). Validation is EXACT-MATCH on the
     loaded feature set, so the cache is valid only for a default full install;
     any feature uninstall/boot-disable falls back to a one-time recompile.
  4. Write Manifest.json (hlslkit.shader_digest, matching Util::ContentHash's
     XXH3-128 algorithm and per-permutation keys) so the runtime's manifest-first
     disk-cache check accepts this cache by content, not just Info.ini's
     coarse feature-set match. Reject blobs without a matching compile
     configuration or readable source instead of shipping unverifiable entries.

The game rejects a blob whose bytes differ from its `bytecodeHashes` record
but never compares against its own compile output (it loads with
SKIP_VALIDATION), so fxc-built blobs are interchangeable with runtime
D3DCompile output. Per-shader staleness used to rely solely on mtimes (source
newer than cache => recompile), which this script's own compile-after-staging
timing plus 7z preserving mtimes through mod-manager extraction made fragile
in practice; the content-digest manifest (step 4) removes that fragility for
any blob it covers.

Usage:
  python tools/build-shader-cache.py --plugin-version 1-7-1-0 [--runtime SE|VR|both]
      [--out dist/shader-cache] [--jobs N] [--skip-compile]

The plugin version must byte-match Plugin::VERSION.string() ("1-7-1-0" form,
visible in OpenShaders.log as "Saved disk cache info (plugin version: X)").
"""

import argparse
import configparser
import hashlib
import importlib.util
import json
import math
import os
import random
import re
import shutil
import subprocess
import sys
import tempfile
import time
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
PHYSICAL_SKY_PROGRAMS = "src/Features/PhysicalSky/ShaderPrograms.def"

CONFIGS = {
    "SE": REPO / ".github/configs/shader-validation.yaml",
    "VR": REPO / ".github/configs/shader-validation-vr.yaml",
}


def shader_directories(source_root: Path, profile: str):
    yield source_root / "package/Shaders"
    for feature in sorted((source_root / "features").iterdir()):
        shaders = feature / "Shaders"
        if shaders.is_dir() and (profile != "aio" or feature_in_aio(feature)):
            yield shaders


def stage_merged_shaders(stage: Path, profile: str = "full") -> None:
    """Stage only the features installed by the requested package."""
    if stage.exists():
        shutil.rmtree(stage)
    for shaders in shader_directories(REPO, profile):
        shutil.copytree(shaders, stage, dirs_exist_ok=True, ignore=shutil.ignore_patterns("Tests"))


# Features that only register on one runtime: the runtime's Info.ini has no section
# for them at all on the other (verified against live SE and VR installs).
RUNTIME_EXCLUDED_FEATURES = {"SE": {"VR"}, "VR": set()}

# Must match Util::CacheInvalidation::BuildCompileFlagsTag(false, false): the shipped cache is built with default flags.
DEFAULT_COMPILE_FLAGS_TAG = "pp=0;afc=0"
DEFAULT_STANDALONE_FLAGS = 34818  # Strictness, optimization level 3 and skip validation.
BLOB_SUFFIXES = {".pso", ".vso", ".gso", ".cso"}

# Must match Util::ShaderCompileFlags::SkipsOptimization / DigestTag: these permutations compile
# with fxc /Od and fold "opt=skip;" into their digest instead of the empty optimized tag.
SKIPPED_OPTIMIZATION_STAGES = {("Effect", "Pixel"), ("Lighting", "Pixel")}
SKIPPED_OPTIMIZATION_TAG = "opt=skip;"
D3D11_MAX_TEXTURE_DIMENSION = 16384
MAX_SHADOW_SAMPLE_MULTIPLIER = 4

# Features whose required companion DLL is not bundled with the AIO.
DEFAULT_DISABLED_COMPANION_FEATURES: set[str] = set()


def feature_declarations(source_root: Path):
    """Yield feature short names, shader defines, and their owning header text."""
    for h in sorted((source_root / "src/Features").rglob("*.h")):
        text = h.read_text(encoding="utf-8", errors="replace")
        short = re.search(r'GetShortName\(\)[^{]*\{\s*return\s+"(\w+)"', text)
        if not short:
            continue
        define = re.search(r'GetShaderDefineName\(\)[^{]*\{\s*return\s+"(\w+)"', text)
        yield short.group(1), define.group(1) if define else "", text


def feature_define_map(source_root: Path) -> dict:
    """Map feature short names to their declared shader defines."""
    return {short: define for short, define, _ in feature_declarations(source_root)}


def static_feature_defines(source_root: Path) -> dict:
    """Discover feature defines with static all-type or shader-type predicates."""
    predicate = re.compile(
        r'HasShaderDefine\(RE::BSShader::Type\s*(\w*)\)\s+override\s*'
        r'\{\s*return\s+([^;]+);\s*\}')
    defines = {}
    for short, define, text in feature_declarations(source_root):
        match = predicate.search(text)
        if not define:
            continue
        if not match:
            implementation = source_root / "src/Features" / f"{short}.cpp"
            if implementation.is_file():
                switch = re.search(
                    rf'bool {short}::HasShaderDefine\(RE::BSShader::Type (\w+)\)\s*'
                    r'\{\s*switch\s*\(\1\)\s*\{\s*((?:case RE::BSShader::Type::\w+:\s*)+)'
                    r'return true;\s*default:\s*return false;\s*\}\s*\}',
                    implementation.read_text(encoding="utf-8-sig"))
                if switch:
                    for shader_type in re.findall(r'Type::(\w+):', switch.group(2)):
                        defines.setdefault(shader_type, set()).add(define)
            continue
        variable, expression = match.groups()
        if expression.strip() == "true":
            defines.setdefault("*", set()).add(define)
            continue
        terms = expression.split("||")
        shader_types = [re.fullmatch(
            rf'\s*{re.escape(variable)}\s*==\s*RE::BSShader::Type::(\w+)\s*', term)
            for term in terms]
        if variable and all(shader_types):
            for shader_type in shader_types:
                defines.setdefault(shader_type.group(1), set()).add(define)
    return defines


def default_feature_option_defines(source_root: Path) -> tuple:
    """Discover default-enabled boolean shader options alongside their owning feature define.

    An option gated on a member function reports runtime readiness rather than a setting, so it counts as enabled.
    """
    defaults = {}
    options = set()
    for source in sorted((source_root / "src/Features").rglob("*.cpp")):
        text = source.read_text(encoding="utf-8", errors="replace")
        if "::GetShaderDefineOptions()" not in text:
            continue
        # NativeLLF is an exclusive boot owner, not a default feature option.
        if source.name == "DX12Control.cpp" and 'return { { "NATIVE_LLF", "1" } };' in text:
            continue
        header = source.with_suffix(".h").read_text(encoding="utf-8", errors="replace")
        owner = re.search(r'GetShaderDefineName\(\)[^{]*\{\s*return\s+"(\w+)"', header)
        body = re.search(r'::GetShaderDefineOptions\(\)\s*\{(.*?)\n\}', text, re.DOTALL)
        branches = re.findall(
            r'if\s*\((?:settings\.)?(\w+)\)\s*\{\s*result\.push_back\(\{\s*"(\w+)"\s*,\s*"([^"]*)"\s*\}\);\s*\}',
            body.group(1) if body else "")
        ready = re.findall(
            r'if\s*\(\w+\(\)\)\s*(?:\{\s*)?\w+\.emplace_back\(\s*"(\w+)"\s*,\s*"([^"]*)"\s*\);',
            body.group(1) if body else "")
        option_count = len(re.findall(r'\.(?:push|emplace)_back\(', body.group(1))) if body else 0
        if not owner or not option_count or len(branches) + len(ready) != option_count:
            raise ValueError(f"Cannot discover default shader options in {source}")
        for name, value in ready:
            options.add(name)
            defaults.setdefault(owner.group(1), set()).add(f"{name}={value}" if value else name)
        for setting, name, value in branches:
            initial = re.search(rf'\b(?:bool|uint|uint32_t)\s+{re.escape(setting)}\s*=\s*(true|false|0|1)\s*;', header)
            if not initial:
                raise ValueError(f"Cannot discover default for {source}: {setting}")
            options.add(name)
            if initial.group(1) in ("true", "1"):
                defaults.setdefault(owner.group(1), set()).add(f"{name}={value}" if value else name)
    return defaults, options


def options_for_features(defines: set, defaults: dict) -> set:
    """Select default shader options only for feature defines present in this request."""
    return {option for owner, options in defaults.items() if owner in defines for option in options}


def utility_option_defines(source_root: Path, present: set, drop: set, defaults: dict) -> set:
    """Options the Utility define builder injects itself, for the permutation flag it tests."""
    feature = feature_define_map(source_root).get("ExtendedMaterials")
    if "LOD_LANDSCAPE" not in present or not feature or feature in drop:
        return set()
    return options_for_features({feature}, defaults) & {"EM_TERRAIN_VT"}


def default_reverse_z_defines(source_root: Path) -> set:
    """Reverse Z's all-shader define when its boot setting defaults to enabled."""
    for short, define, text in feature_declarations(source_root):
        if short == "ReverseZ" and define and re.search(
                r"\bbool\s+EnableReverseZ(?:Buffer)?\s*=\s*true\s*;", text):
            return {define}
    return set()


def unsupported_runtime_features(source_root: Path, runtime: str) -> set:
    """Features the production loader refuses in a non-developer VR session."""
    if runtime != "VR":
        return set()
    return {short for short, _, text in feature_declarations(source_root)
            if re.search(r'SupportsVR\(\)\s+override\s*\{\s*return\s+false\s*;', text)}


def default_disabled_features(source_root: Path) -> set:
    """Match the runtime boot defaults from each feature's stage and EnableAtBoot flag."""
    sys.path.insert(0, str(Path(__file__).parent))
    from feature_version_audit import STAGE_RELEASE, stage_from_content

    out = set()
    for ini_path in sorted((source_root / "features").glob("*/Shaders/Features/*.ini")):
        content = ini_path.read_text(encoding="utf-8-sig", errors="replace")
        boot_disabled = re.search(
            r"^[ \t]*EnableAtBoot[ \t]*=[ \t]*(?:false|0|no|off)(?=[ \t\r\n;#]|$)", content, re.I | re.M
        )
        if boot_disabled or (stage_from_content(content) != STAGE_RELEASE and not re.search(
            r"^[ \t]*EnableAtBoot[ \t]*=[ \t]*(?:true|1|yes|on)(?=[ \t\r\n;#]|$)", content, re.I | re.M
        )):
            out.add(ini_path.stem)
    return out


# AIO membership truthy values / keys -- must match CMake's feature_in_aio()
# (cmake/AioPartition.cmake, the packaging authority). The --check-aio-partition
# guard fails CI if this drifts from CMake, so the prebuilt cache can never omit an
# AIO feature (a mismatch strips its define + manifest section -> forced recompile).
_AIO_TRUTHY = {"true", "1", "yes", "on"}
_AIO_LINE_RE = re.compile(r"^[ \t]*(?:autoupload|aio)[ \t]*=[ \t]*(.*)$", re.IGNORECASE)


def feature_in_aio(feature_dir: Path) -> bool:
    """Mirror of CMake feature_in_aio(): a feature ships in the AIO if it has a CORE
    marker, or a Features/*.ini sets `autoupload`/`aio` to a truthy value."""
    if (feature_dir / "CORE").exists():
        return True
    for ini in feature_dir.glob("Shaders/Features/*.ini"):
        for line in ini.read_text(encoding="utf-8-sig", errors="replace").splitlines():
            m = _AIO_LINE_RE.match(line)
            if m and m.group(1).strip().lower() in _AIO_TRUTHY:
                return True
    return False


def aio_feature_dirs(source_root: Path) -> set:
    """Feature directory names shipped in the AIO (the partition key CMake emits).
    Mirrors CMake feature_in_aio() exactly -- CORE features qualify with no ini."""
    return {
        d.name
        for d in (source_root / "features").iterdir()
        if d.is_dir() and feature_in_aio(d)
    }


def aio_feature_stems(source_root: Path) -> set:
    """Feature ini stems shipped in the AIO (CORE / autoupload / aio truthy)."""
    stems = set()
    for feature_dir in sorted((source_root / "features").iterdir()):
        inis = list(feature_dir.glob("Shaders/Features/*.ini"))
        if inis and feature_in_aio(feature_dir):
            stems.update(i.stem for i in inis)
    return stems


def check_aio_partition(source_root: Path, cmake_list_file: Path) -> int:
    """Fail if this script's AIO partition disagrees with CMake's emitted list
    (cmake_list_file: one feature dir name per line, from cmake/emit-aio-features.cmake).
    Keeps the Python and CMake feature_in_aio() implementations from drifting; assumes
    the default config (AIO_INCLUDE_NON_AUTOUPLOAD=OFF, which CI uses)."""
    cmake_set = {l.strip() for l in cmake_list_file.read_text(encoding="utf-8").splitlines() if l.strip()}
    py_set = aio_feature_dirs(source_root)
    if cmake_set == py_set:
        print(f"AIO partition consistent ({len(py_set)} features).")
        return 0
    print("ERROR: AIO partition mismatch between CMake's feature_in_aio() "
          "(cmake/AioPartition.cmake) and tools/build-shader-cache.py. Reconcile the two "
          "so the cache ships every AIO feature.", file=sys.stderr)
    if cmake_set - py_set:
        print(f"  shipped by CMake but missing from cache builder: {sorted(cmake_set - py_set)}", file=sys.stderr)
    if py_set - cmake_set:
        print(f"  in cache builder but not shipped by CMake: {sorted(py_set - cmake_set)}", file=sys.stderr)
    return 1

def check_default_disabled(source_root: Path, feature_versions_header: Path) -> int:
    """Fail if this script's default-disabled feature set disagrees with
    the CMake-generated FeatureVersions.h (feature_versions_header: build/*/cmake/
    FeatureVersions.h from a configured build). Keeps the Python ini parse
    (default_disabled_features, via feature_version_audit.stage_from_content) from
    drifting from Feature::IsDisabledByDefault()'s C++ set -- a drift here means the
    prebuilt cache's Info.ini/stripped defines disagree with what a default install
    actually loads, holding the whole disk cache on every fresh boot (see
    src/Utils/CacheInvalidation.h's HasMissingFeature)."""
    text = feature_versions_header.read_text(encoding="utf-8", errors="replace")
    m = re.search(r"FEATURE_DEFAULT_DISABLED_NAMES\s*\{(.*?)\}", text, re.DOTALL)
    if not m:
        print(f"ERROR: could not find FEATURE_DEFAULT_DISABLED_NAMES in {feature_versions_header}",
              file=sys.stderr)
        return 1
    cpp_set = set(re.findall(r'"(\w+)"sv', m.group(1)))
    py_set = default_disabled_features(source_root)
    if cpp_set == py_set:
        print(f"Default-disabled feature set consistent ({len(py_set)} features).")
        return 0
    print("ERROR: default-disabled feature set mismatch between CMake's generated "
          "FeatureVersions.h (FEATURE_DEFAULT_DISABLED_NAMES) and "
          "tools/build-shader-cache.py's default_disabled_features(). Reconcile the two "
          "so the prebuilt cache's Info.ini matches what a default install loads.", file=sys.stderr)
    if cpp_set - py_set:
        print(f"  disabled by C++ but missing from cache builder: {sorted(cpp_set - py_set)}", file=sys.stderr)
    if py_set - cpp_set:
        print(f"  in cache builder but not disabled by C++: {sorted(py_set - cpp_set)}", file=sys.stderr)
    return 1


def check_default_disabled_stage_list(source_root: Path, stage_list_file: Path) -> int:
    """Cheaper sibling of check_default_disabled(): compares against a plain
    feature-name list (one per line, from cmake/emit-default-disabled-features.cmake)
    instead of a configured build's generated FeatureVersions.h. Same drift this
    guards against (see check_default_disabled's docstring), but the CMake side
    reuses cmake/FeatureStaging.cmake standalone (no project()/vcpkg configure), so
    this can run in the same cheap, cache-free CI job as --check-aio-partition."""
    cmake_set = {line.strip() for line in stage_list_file.read_text(encoding="utf-8").splitlines() if line.strip()}
    py_set = default_disabled_features(source_root)
    if cmake_set == py_set:
        print(f"Default-disabled feature set consistent ({len(py_set)} features).")
        return 0
    print("ERROR: default-disabled feature set mismatch between CMake's "
          "cmake/FeatureStaging.cmake and "
          "tools/build-shader-cache.py's default_disabled_features(). Reconcile the two "
          "so the prebuilt cache's Info.ini matches what a default install loads.", file=sys.stderr)
    if cmake_set - py_set:
        print(f"  disabled by CMake but missing from cache builder: {sorted(cmake_set - py_set)}", file=sys.stderr)
    if py_set - cmake_set:
        print(f"  in cache builder but not disabled by CMake: {sorted(py_set - cmake_set)}", file=sys.stderr)
    return 1


_IS_DISABLED_BY_DEFAULT_RE = re.compile(
    r"virtual\s+bool\s+IsDisabledByDefault\s*\(\s*\)\s*const\s*\{(.*?)\}", re.DOTALL)


def check_is_disabled_by_default_formula(source_root: Path) -> int:
    """Fail if src/Feature.h's IsDisabledByDefault() no longer matches the fork's
    generated boot defaults, or if any other file under src/ overrides it. Neither this script's
    default_disabled_features() nor check_default_disabled()'s FeatureVersions.h
    comparison reads this method body -- both only compare default-disabled name sets,
    which stay in sync even if the boolean formula itself regains an IsCore() gate
    (a real risk on every upstream sync, since upstream's own formula has one)."""
    feature_h = source_root / "src" / "Feature.h"
    text = feature_h.read_text(encoding="utf-8", errors="replace")
    m = _IS_DISABLED_BY_DEFAULT_RE.search(text)
    if not m:
        print(f"ERROR: could not find `virtual bool IsDisabledByDefault() const {{...}}` "
              f"in {feature_h} -- signature changed, update this guard's regex.", file=sys.stderr)
        return 1
    body = re.sub(r"\s+", "", m.group(1))
    expected_body = "returnFeatureVersions::FEATURE_DEFAULT_DISABLED_NAMES.contains(const_cast<Feature*>(this)->GetShortName());"
    if body != expected_body:
        if "IsCore()" in body:
            print("ERROR: Feature::IsDisabledByDefault() gates on IsCore(). This fork ships "
                  "ONLY an AIO bundle (no per-feature opt-in), so gating default-disable on "
                  "IsCore() silently re-enables every non-core Alpha/Beta feature by default. "
                  "Use the generated default-disabled set.",
                  file=sys.stderr)
        else:
            print(f"ERROR: Feature::IsDisabledByDefault() body changed unexpectedly: {body!r}, "
                  f"expected {expected_body!r}. Update this guard if the change is intentional, "
                  "or revert if it silently regresses which features start disabled by default.",
                  file=sys.stderr)
        return 1
    override_re = re.compile(r"\w+::IsDisabledByDefault\s*\(|IsDisabledByDefault\s*\([^)]*\)\s*const\s*override")
    overrides = []
    for cpp_path in (sorted((source_root / "src").rglob("*.h"))
                      + sorted((source_root / "src").rglob("*.hpp"))
                      + sorted((source_root / "src").rglob("*.cpp"))):
        if cpp_path == feature_h:
            continue
        if override_re.search(cpp_path.read_text(encoding="utf-8", errors="replace")):
            overrides.append(cpp_path.relative_to(source_root))
    if overrides:
        print("ERROR: IsDisabledByDefault() is overridden outside src/Feature.h: "
              f"{[str(p) for p in overrides]}. A per-feature override bypasses this guard "
              "entirely -- confirm the override still honors the AIO-bundling invariant "
              "above, then adjust this guard to also validate it.", file=sys.stderr)
        return 1
    print("Feature::IsDisabledByDefault() formula consistent (no IsCore() gate, no override).")
    return 0


IMAGESPACE_DIRS = {
    # (SE enum, VR enum) -> runtime fxpFilename dir; from RE/I/ImageSpaceManager.h X/X2 macros.
    (0, 0): "WorldMap",
    (1, 1): "Refraction",
    (2, 2): "ISFXAA",
    (3, 3): "DepthOfField",
    (5, 5): "RadialBlur",
    (6, 6): "FullScreenBlur",
    (7, 7): "GetHit",
    (8, 8): "Map",
    (9, 9): "Blur3",
    (10, 10): "Blur5",
    (11, 11): "Blur7",
    (12, 12): "Blur9",
    (13, 13): "Blur11",
    (14, 14): "Blur13",
    (15, 15): "Blur15",
    (16, 16): "BlurNonHDR3",
    (17, 17): "BlurNonHDR5",
    (18, 18): "BlurNonHDR7",
    (19, 19): "BlurNonHDR9",
    (20, 20): "BlurNonHDR11",
    (21, 21): "BlurNonHDR13",
    (22, 22): "BlurNonHDR15",
    (23, 23): "BlurBrightPass3",
    (24, 24): "BlurBrightPass5",
    (25, 25): "BlurBrightPass7",
    (26, 26): "BlurBrightPass9",
    (27, 27): "BlurBrightPass11",
    (28, 28): "BlurBrightPass13",
    (29, 29): "BlurBrightPass15",
    (30, 30): "HDR",
    (31, 31): "WaterDisplacement",
    (32, 32): "VolumetricLighting",
    (33, 33): "Noise",
    (34, 34): "ISCopy",
    (35, 35): "ISCopyDynamicFetchDisabled",
    (36, 36): "ISCopyScaleBias",
    (37, 37): "ISCopyCustomViewport",
    (38, 38): "ISCopyGrayScale",
    (39, 39): "ISRefraction",
    (40, 40): "ISDoubleVision",
    (41, 41): "ISCopyTextureMask",
    (42, 42): "ISMap",
    (43, 43): "ISWorldMap",
    (44, 44): "ISWorldMapNoSkyBlur",
    (45, 45): "ISDepthOfField",
    (46, 46): "ISDepthOfFieldFogged",
    (47, 47): "ISDepthOfFieldMaskedFogged",
    (49, 49): "ISDistantBlur",
    (50, 50): "ISDistantBlurFogged",
    (51, 51): "ISDistantBlurMaskedFogged",
    (52, 52): "ISRadialBlur",
    (53, 53): "ISRadialBlurMedium",
    (54, 54): "ISRadialBlurHigh",
    (55, 55): "ISHDRTonemapBlendCinematic",
    (56, 56): "ISHDRTonemapBlendCinematicFade",
    (57, 57): "ISHDRDownSample16",
    (58, 58): "ISHDRDownSample4",
    (59, 59): "ISHDRDownSample16Lum",
    (60, 60): "ISHDRDownSample4RGB2Lum",
    (61, 61): "ISHDRDownSample4LumClamp",
    (62, 62): "ISHDRDownSample4LightAdapt",
    (63, 63): "ISHDRDownSample16LumClamp",
    (64, 64): "ISHDRDownSample16LightAdapt",
    (65, 65): "ISBlur3",
    (66, 66): "ISBlur5",
    (67, 67): "ISBlur7",
    (68, 68): "ISBlur9",
    (69, 69): "ISBlur11",
    (70, 70): "ISBlur13",
    (71, 71): "ISBlur15",
    (72, 72): "ISNonHDRBlur3",
    (73, 73): "ISNonHDRBlur5",
    (74, 74): "ISNonHDRBlur7",
    (75, 75): "ISNonHDRBlur9",
    (76, 76): "ISNonHDRBlur11",
    (77, 77): "ISNonHDRBlur13",
    (78, 78): "ISNonHDRBlur15",
    (79, 79): "ISBrightPassBlur3",
    (80, 80): "ISBrightPassBlur5",
    (81, 81): "ISBrightPassBlur7",
    (82, 82): "ISBrightPassBlur9",
    (83, 83): "ISBrightPassBlur11",
    (84, 84): "ISBrightPassBlur13",
    (85, 85): "ISBrightPassBlur15",
    (86, 86): "ISWaterDisplacementClearSimulation",
    (87, 87): "ISWaterDisplacementTexOffset",
    (88, 88): "ISWaterDisplacementWadingRipple",
    (89, 89): "ISWaterDisplacementRainRipple",
    (90, 90): "ISWaterWadingHeightmap",
    (91, 91): "ISWaterRainHeightmap",
    (92, 92): "ISWaterBlendHeightmaps",
    (93, 93): "ISWaterSmoothHeightmap",
    (94, 94): "ISWaterDisplacementNormals",
    (95, 95): "ISNoiseScrollAndBlend",
    (96, 96): "ISNoiseNormalmap",
    (97, 97): "ISVolumetricLighting",
    (98, 101): "ISLocalMap",
    (99, 102): "ISAlphaBlend",
    (100, 103): "ISLensFlare",
    (101, 104): "ISLensFlareVisibility",
    (102, 105): "ISApplyReflections",
    (103, 106): "ISApplyVolumetricLighting",
    (104, 107): "ISBasicCopy",
    (105, 108): "ISBlur",
    (106, 109): "ISVolumetricLightingBlurHCS",
    (107, 110): "ISVolumetricLightingBlurVCS",
    (108, 111): "ISReflectionBlurHCS",
    (109, 112): "ISReflectionBlurVCS",
    (110, 113): "ISParallaxMaskBlurHCS",
    (111, 114): "ISParallaxMaskBlurVCS",
    (112, 115): "ISDepthOfFieldBlurHCS",
    (113, 116): "ISDepthOfFieldBlurVCS",
    (114, 117): "ISCompositeVolumetricLighting",
    (115, 118): "ISCompositeLensFlare",
    (116, 119): "ISCompositeLensFlareVolumetricLighting",
    (117, 120): "ISCopySubRegionCS",
    (118, 121): "ISDebugSnow",
    (119, 122): "ISDownsample",
    (120, 123): "ISDownsampleIgnoreBrightest",
    (121, 124): "ISDownsampleCS",
    (122, 125): "ISDownsampleIgnoreBrightestCS",
    (123, 128): "ISExp",
    (124, 130): "ISIBLensFlares",
    (125, 131): "ISLightingComposite",
    (126, 132): "ISLightingCompositeNoDirectionalLight",
    (127, 133): "ISLightingCompositeMenu",
    (128, 134): "ISPerlinNoiseCS",
    (129, 135): "ISPerlinNoise2DCS",
    (130, 145): "ReflectionsRayTracing",
    (131, 146): "ISReflectionsDebugSpecMask",
    (132, 147): "ISSAOBlurH",
    (133, 148): "ISSAOBlurV",
    (134, 149): "ISSAOBlurHCS",
    (135, 150): "ISSAOBlurVCS",
    (136, 151): "ISSAOCameraZ",
    (137, 152): "ISSAOCameraZAndMipsCS",
    (138, 153): "ISSAOCompositeSAO",
    (139, 154): "ISSAOCompositeFog",
    (140, 155): "ISSAOCompositeSAOFog",
    (141, 156): "ISMinify",
    (142, 157): "ISMinifyContrast",
    (143, 158): "ISSAORawAO",
    (144, 159): "ISSAORawAONoTemporal",
    (145, 160): "ISSAORawAOCS",
    (146, 161): "ISSILComposite",
    (147, 162): "ISSILRawInd",
    (148, 163): "ISSimpleColor",
    (149, 164): "ISDisplayDepth",
    (150, 165): "ISSnowSSS",
    (151, 166): "ISTemporalAA",
    (152, 167): "ISTemporalAA_UI",
    (153, 168): "ISTemporalAA_Water",
    (154, 169): "ISUpsampleDynamicResolution",
    (155, 170): "ISWaterBlend",
    (156, 171): "ISUnderwaterMask",
    (157, 172): "ISWaterFlow",
}



def write_info_ini(cache_dir: Path, stage: Path, plugin_version: str, runtime: str, include_stems=None, disabled_stems=None) -> int:
    """Emit Info.ini matching ShaderCache::WriteDiskCacheInfo's output format.
    include_stems limits sections to the target profile (AIO default install);
    disabled_stems (default-disabled stages plus required external dependencies) marks
    which of those sections a default install actually loads with Enabled=false."""
    disabled_stems = (disabled_stems or set()) | unsupported_runtime_features(REPO, runtime)
    lines = ["[Cache]", f"PluginVersion = {plugin_version}", f"CompileFlags = {DEFAULT_COMPILE_FLAGS_TAG}",
             f"Runtime = {runtime}", "RequireDigestForReuse = false", "", ""]
    count = 0
    for ini_path in sorted((stage / "Features").glob("*.ini")):
        if ini_path.stem in RUNTIME_EXCLUDED_FEATURES[runtime]:
            continue
        if include_stems is not None and ini_path.stem not in include_stems:
            continue
        cp = configparser.ConfigParser()
        cp.read(ini_path, encoding="utf-8-sig")
        version = cp.get("Info", "Version", fallback=None)
        if not version:
            print(f"WARN: {ini_path.name} has no Info/Version; skipped", file=sys.stderr)
            continue
        if ini_path.stem in disabled_stems:
            retained_version = version if ini_path.stem in DEFAULT_DISABLED_COMPANION_FEATURES else ""
            lines += [f"[{ini_path.stem}]", "Enabled = false", f"Version = {retained_version}", "", ""]
        else:
            lines += [f"[{ini_path.stem}]", "Enabled = true", f"Version = {version}", "", ""]
        count += 1
    # UTF-8 BOM and CRLF to byte-match the runtime's SimpleIni output.
    (cache_dir / "Info.ini").write_bytes(
        b"\xef\xbb\xbf" + "\r\n".join(lines).encode("utf-8")
    )
    return count


def filter_profile_defines(config: Path, out: Path, drop: set, source_root: Path = None) -> Path:
    """Apply disabled features and current static feature declarations to a compile config."""
    import yaml

    cfg = yaml.safe_load(config.read_text(encoding="utf-8"))
    source_root = source_root or REPO
    runtime = "VR" if "VR" in cfg.get("common_defines", []) else "SE"
    feature_names = feature_define_map(source_root)
    option_defaults, option_names = default_feature_option_defines(source_root)
    global_defines = default_reverse_z_defines(source_root)
    reverse_z = feature_names.get("ReverseZ")
    if reverse_z and reverse_z not in global_defines:
        drop = drop | {reverse_z}
    drop = drop | {feature_names[name] for name in unsupported_runtime_features(source_root, runtime)
                   if feature_names.get(name) and name != "DX12"}

    def scrub(node):
        if isinstance(node, dict):
            for k, v in node.items():
                if k in ("common_defines", "defines") and isinstance(v, list):
                    node[k] = [d for d in v if d.split("=", 1)[0] not in drop | option_names]
                else:
                    scrub(v)
        elif isinstance(node, list):
            for v in node:
                scrub(v)

    scrub(cfg)
    source_root = source_root or REPO
    feature_defines = static_feature_defines(source_root)
    for shader in cfg["shaders"]:
        for stage in shader["configs"].values():
            common = {define.split("=", 1)[0] for define in stage.get("common_defines", [])}
            for entry in stage["entries"]:
                shader_type = entry["entry"].split(":", 1)[0]
                defines = entry.get("defines", [])
                present = common | {define.split("=", 1)[0] for define in defines}
                declared = feature_defines.get(shader_type, set())
                # Utility's separate define builder only injects Reverse Z.
                if shader_type != "Utility":
                    declared = declared | feature_defines.get("*", set())
                added = (global_defines | declared) - drop - present
                added |= options_for_features((present | added) - drop, option_defaults)
                if shader_type == "Utility":
                    added |= utility_option_defines(source_root, present, drop, option_defaults)
                if added:
                    entry["defines"] = sorted(set(defines) | added)
    out.write_text(yaml.safe_dump(cfg, sort_keys=False), encoding="utf-8")
    return out


def remap_imagespace_dirs(cache_dir: Path, runtime: str) -> dict:
    """hlslkit names output dirs by source-file stem, but the runtime reads
    ImageSpace blobs from per-technique dirs named by fxpFilename, selected by
    the descriptor (= ImageSpaceManager effect enum, which differs SE vs VR for
    X2 entries). Move each IS blob to its technique dir; verified byte-identical
    naming against runtime-written caches on both runtimes.

    Returns {technique_dir_name: source_stem} for every dir this actually renamed."""
    idx = 1 if runtime == "VR" else 0
    by_desc = {k[idx]: v for k, v in IMAGESPACE_DIRS.items()}
    keep = {".pso", ".vso", ".cso"}
    renamed = {}
    for d in sorted(cache_dir.iterdir()):
        if not d.is_dir() or not d.name.startswith("IS"):
            continue
        for f in sorted(d.iterdir()):
            if f.suffix.lower() not in keep:
                continue
            try:
                desc = int(f.stem, 16)
            except ValueError:
                continue
            target = by_desc.get(desc)
            if target and target != d.name:
                renamed[target] = d.name
                dest = cache_dir / target
                dest.mkdir(exist_ok=True)
                f.replace(dest / f.name)
        if not any(d.iterdir()):
            d.rmdir()
    return renamed


_SHADER_STAGES = {"PSHADER": ("Pixel", ".pso"), "VSHADER": ("Vertex", ".vso"), "COMPUTESHADER": ("Compute", ".cso")}
_PROFILE_BY_STAGE = {"PSHADER": "ps_5_0", "VSHADER": "vs_5_0", "COMPUTESHADER": "cs_5_0"}
_STAGE_BY_CLASS = {shader_class: stage for stage, (shader_class, _) in _SHADER_STAGES.items()}
_HLSLKIT_STAGES = {"CSHADER": "COMPUTESHADER"}
_COMPILE_ONLY_DEFINES = {
    "PSHADER", "VSHADER", "COMPUTESHADER", "VR", "DEBUG", "_DEBUG", "D3D_DEBUG_INFO",
    "D3DCOMPILE_DEBUG", "D3DCOMPILE_SKIP_OPTIMIZATION", "D3DCOMPILE_AVOID_FLOW_CONTROL",
}


def compute_stage_define(source_root: Path) -> str:
    """Compute stage macro the selected sources compile under; releases before the unification use CSHADER."""
    cache = source_root / "src/ShaderCache.cpp"
    legacy = cache.is_file() and '"CSHADER"' in cache.read_text(encoding="utf-8", errors="replace")
    return "CSHADER" if legacy else "COMPUTESHADER"


def skip_optimization_arguments() -> list:
    """hlslkit-compile arguments compiling SKIPPED_OPTIMIZATION_STAGES with /Od under the /Od warning policy."""
    stages = ",".join(sorted(f"{shader}.hlsl:{_STAGE_BY_CLASS[shader_class]}" for shader, shader_class in SKIPPED_OPTIMIZATION_STAGES))
    return ["--skip-optimization", stages, "--skip-optimization-suppress-warnings", ",".join(sorted(_UNOPTIMIZED_ACCEPTED_WARNINGS))]


def filter_skipped_stages(config: Path, out: Path) -> Path:
    """Write a copy of a compile config holding only the SKIPPED_OPTIMIZATION_STAGES permutations."""
    import yaml

    cfg = yaml.safe_load(config.read_text(encoding="utf-8"))
    stages = {}
    for shader, shader_class in SKIPPED_OPTIMIZATION_STAGES:
        stages.setdefault(f"{shader}.hlsl", set()).add(_STAGE_BY_CLASS[shader_class])
    kept = []
    for entry in cfg.get("shaders") or []:
        wanted = stages.get(entry.get("file"))
        configs = {stage: value for stage, value in (entry.get("configs") or {}).items() if wanted and stage in wanted}
        if configs:
            kept.append({**entry, "configs": configs})
    cfg["shaders"] = kept
    out.write_text(yaml.safe_dump(cfg, sort_keys=False), encoding="utf-8")
    return out


# Cache suffix to the shader class a skipped stage is keyed on, derived from _SHADER_STAGES so a
# new stage cannot be added in one place and silently skipped in skips_optimization().
_CLASS_BY_SUFFIX = {suffix: shader_class for shader_class, suffix in _SHADER_STAGES.values()}

# hlslkit's release pass strips these (compile_shader's debug_defines default) so /O3 blobs never see
# them; a /Od command that emitted them would compile against macros the shipped cache never had.
_RELEASE_STRIPPED_DEFINES = {
    "DEBUG", "_DEBUG", "D3D_DEBUG_INFO", "D3DCOMPILE_DEBUG", "D3DCOMPILE_SKIP_OPTIMIZATION",
}


def skips_optimization(relative_path: str) -> bool:
    """Whether this cache blob's permutation compiles with fxc /Od rather than /O3."""
    path = Path(relative_path)
    shader_class = _CLASS_BY_SUFFIX.get(path.suffix.lower())
    return (path.parent.as_posix(), shader_class) in SKIPPED_OPTIMIZATION_STAGES


def skipped_permutation_present(cache_dir: Path, config: Path, runtime: str) -> bool:
    """Whether this compile config contains any permutation the runtime builds unoptimized."""
    return any(Path(source).stem in {name for name, _ in SKIPPED_OPTIMIZATION_STAGES}
               for source, _ in release_shader_permutations(config, runtime, REPO).values())


def permutation_identity(source: str, defines) -> dict:
    """Reconstruct one permutation's compile inputs from a recorded request or a config entry.

    Both a CompileConfig entry and a supplementary request describe the same four things, so a
    single command builder can re-emit either.
    """
    return {"source": source, "defines": list(defines)}


def cache_shader_permutations(config: Path, runtime: str) -> dict:
    """Map compiled blobs to their source and ShaderCache.cpp's GetShaderString key."""
    from hlslkit.compile_shaders import parse_shader_configs

    idx = 1 if runtime == "VR" else 0
    imagespace_names = {descriptors[idx]: name for descriptors, name in IMAGESPACE_DIRS.items()}
    permutations = {}
    for source, stage, entry, defines in parse_shader_configs(str(config)):
        stage = _HLSLKIT_STAGES.get(stage, stage)
        shader_class, suffix = _SHADER_STAGES[stage]
        descriptor = int(entry.rsplit(":", 1)[1], 16)
        shader_name = Path(source).stem
        if shader_name.startswith("IS"):
            shader_name = imagespace_names.get(descriptor, shader_name)
        key_defines = []
        for define in defines:
            name, _, value = define.partition("=")
            if name not in _COMPILE_ONLY_DEFINES:
                key_defines.append(f"{name}={value}" if value else name)
        key = f"{shader_name}:{shader_class}:" + "".join(
            define + " " for define in sorted(key_defines, key=lambda define: define.split("=", 1)[0]))
        relative_path = f"{shader_name}/{descriptor:X}{suffix}"
        permutation = (source, key)
        if relative_path in permutations and permutations[relative_path] != permutation:
            raise ValueError(f"Conflicting shader permutations for {relative_path}")
        permutations[relative_path] = permutation
    return permutations


def standalone_compile_key(source: str, entry: str, profile: str, flags: int, defines: list) -> str:
    """Match Util::StandaloneShaderCacheKey's portable, canonical bytecode key."""
    from hlslkit.shader_digest import hash_string, to_hex

    parts = ["standalone-v1", source, entry, profile, str(flags)]
    for name, value in sorted(dict(defines).items()):
        parts.extend((name, "0" if value is None else "1"))
        if value is not None:
            parts.append(value)
    return to_hex(hash_string("\0".join(parts)))


def physical_sky_shader_requests(source_root: Path, runtime: str) -> list:
    """Read the same shader declarations Physical Sky queues at boot."""
    programs = source_root / PHYSICAL_SKY_PROGRAMS
    if not programs.is_file():
        return []
    stages = {"Compute": ("cs_5_0", "COMPUTESHADER"), "Vertex": ("vs_5_0", "VSHADER"), "Pixel": ("ps_5_0", "PSHADER")}
    requests = []
    for line in programs.read_text(encoding="utf-8").splitlines():
        line = line.strip()
        if not line.startswith("SKY_SHADER("):
            continue
        _, stage, _, arguments = line.removeprefix("SKY_SHADER(").removesuffix(")").split(",", 3)
        source, entry, *options = json.loads("[" + arguments.replace("{", "[").replace("}", "]") + "]")
        profile, stage_define = stages[stage.strip()]
        defines = {**dict(options), stage_define: "", "WINPC": "", "DX11": ""}
        requests.append({"kind": "standalone", "runtime": runtime, "source": f"PhysicalSky/{source}",
                         "profile": profile, "entryPoint": entry, "flags": DEFAULT_STANDALONE_FLAGS,
                         "defines": sorted(defines.items())})
    return requests


def engine_macros(key: str) -> dict:
    return {name: value or None for name, _, value in
            (define.partition("=") for define in key.split(":", 2)[2].split())}


def engine_shader_key(shader: str, stage: str, names: dict) -> str:
    return f"{shader}:{stage}:" + "".join(
        name + (f"={value}" if value else "") + " " for name, value in sorted(names.items()))


def post_processing_requests(add, variants):
    """Cover the pipeline programs created at startup and the default graded composite."""
    def program(source, entry="main", defines=None):
        stage = entry[:2].lower() if entry != "main" else source.split(".")[-2]
        add("PostProcessing/" + source, stage + "_5_0", defines or {}, entry=entry)

    add("PostProcessing/fullscreen.hlsli", "vs_5_0", entry="FullscreenTriangleVS")
    for source in ("copy.ps", "Border/border.cs", "Border/border_clear_mv.cs", "Camera/camera.ps",
                   "Camera/camera_finish.ps", "Vignette/vignette.ps"):
        program(source + ".hlsl")
    for direction in ("horizontal", "vertical", "neighbor", "blur"):
        program(f"MotionBlur/motionblur_{direction}pass.cs.hlsl")
    for entry in ("Threshold", "Downsample", "Upsample", "Composite"):
        program("CODBloom/bloom.ps.hlsl", "PS_" + entry)
    program("CODBloom/bloom.ps.hlsl", "PS_Downsample", {"FIRST_MIP": ""})
    tones = {d.split("=", 1)[1] for variant in variants.get("PostProcessing/ColorGrading/colorgrading.hlsl", [])
             for d in variant["defines"] if d.startswith("TONEMAP_FUNC=")}
    for entry in ("CSLUTGen", "VSColorGrading", "PSColorGrading", "PSColorGradingMirror"):
        for tone in sorted(tones or {"GT7ToneMapping", "OpenDRTTransform"}):
            program("ColorGrading/colorgrading.hlsl", entry, {"TONEMAP_FUNC": tone})
    flags = ("HAS_BLOOM", "HAS_LENS_FLARE", "HAS_GLARE", "HAS_EXPOSURE", "HAS_LOCAL_EXPOSURE", "HAS_PHYSICAL_LENS")
    for mask in range(1 << len(flags)):
        defines = {name: "" for bit, name in enumerate(flags) if mask & (1 << bit)}
        for output in ({}, {"COMPOSITE_APPLY_LUT": ""}, {"COMPOSITE_CONVERT_OUTPUT": ""}):
            program("Composite/composite.ps.hlsl", "PSComposite", defines | output)
    for entry in ("UpdateFocus", "CalculateCoC", "CoCTileFlatten", "CoCTileDilateH", "CoCTileDilateV",
                  "Downsample", "DownsampleLegacy", "ReduceColorCoC", "ReduceColor", "FarBlur", "NearBlur",
                  "GatherPostfilter", "Combiner", "PostSmoothing1", "PostSmoothing2AndFocusing"):
        program("DoF/dof.cs.hlsl", "CS_" + entry)
    for entry in ("CS_FarGather", "CS_NearGather"):
        for rings in ("4", "5"):
            program("DoF/dof.cs.hlsl", entry, {"GATHER_RING_COUNT": rings})
    for entry in ("CS_Histogram", "CS_Average"):
        program("HistogramAutoExposure/histogram.cs.hlsl", entry)
    for entry in ("CSSetupLogLuminance", "CSDownsampleLogLuminance", "CSBlurHorizontal", "CSBlurVertical", "CSBuildLuminanceGrid"):
        program("LocalExposure/localexposure.cs.hlsl", entry)
    for entry in ("CSThreshold", "CSGhostHalo", "CSFlareDown", "CSFlareUp"):
        program("LensFlare/lensflare.cs.hlsl", entry)
    for entry in ("CSBokehPrepare", "CSFFTThreshold", "CSFFTGhostCompose", "CS_Multiply"):
        program("LensFlare/lensflare_fft.cs.hlsl", entry)
    program("LensFlare/lensflare_fft.cs.hlsl", "CSFFTGhostCompose", {"FIRST_GROUP": ""})
    for entry in ("Threshold", "Aperture", "TearFilm", "Multiply", "Pack", "Composite"):
        program(f"PhysicalGlare/{entry.lower()}.cs.hlsl", "CS_" + entry)
    program("PhysicalGlare/psf.cs.hlsl", "CS_ChromaticBlur")
    for source in ("PhysicalGlare/fft.cs.hlsl", "LensFlare/lensflare_fft.cs.hlsl"):
        for size in ("128", "256", "512", "1024"):
            for axis in ("ROW_PASS", "COL_PASS"):
                for direction in ("FORWARD", "INVERSE"):
                    program(source, "CS_FFT", {"FFT_SIZE": size, axis: "", direction: ""})


def screen_space_gi_requests(add, runtime):
    """Cover ScreenSpaceGI::CompileComputeShaders, including AO with full GI resources."""
    for resolution in ({}, {"HALF_RES": ""}, {"QUARTER_RES": ""}):
        for temporal in ({}, {"TEMPORAL_DENOISER": ""}):
            for lighting in ({}, {"GI": ""}, {"GI": "", "GI_SPECULAR": ""}):
                common = resolution | temporal | lighting
                add("ScreenSpaceGI/prefilterDepths.cs.hlsl", "cs_5_0", common | {"LINEAR_FILTER": ""})
                for name in ("prefilterNormal", "prefilterRadiance", "radianceDisocc", "blur", "upsample"):
                    add(f"ScreenSpaceGI/{name}.cs.hlsl", "cs_5_0", common)
                eyes = [common]
                if runtime == "VR":
                    stereo = common | {"FRAMEBUFFER": ""}
                    add("ScreenSpaceGI/stereoSync.cs.hlsl", "cs_5_0", stereo)
                    add("ScreenSpaceGI/reproject.cs.hlsl", "cs_5_0", stereo, stereo | {"DEBUG_DISOCCLUSION": ""})
                    if "GI_SPECULAR" not in lighting:
                        eyes.append(stereo | {"STEREO_EYE0_ONLY": ""})
                for eye in eyes:
                    add("ScreenSpaceGI/gi.cs.hlsl", "cs_5_0", eye, eye | {"ADAPTIVE_SAMPLING": ""})


def add_runtime_programs(add, requests, source_root, runtime, directories, sweep):
    """Fill missing entry points from the runtime sweep, keeping captured and feature-specific macros."""
    spec = importlib.util.spec_from_file_location("runtime_shaders", Path(__file__).with_name("validate-runtime-shaders.py"))
    validator = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(validator)
    covered = {(r["source"], r["profile"], r["entryPoint"]) for r in requests if r["kind"] == "standalone"}
    files = ((path.relative_to(root).as_posix(), path) for root in directories for path in root.rglob("*.hlsl")
             if "PostProcessing" not in path.relative_to(root).parts)
    jobs, _ = validator.collect_jobs(files, sweep, source_root)
    vr_only = ("VR/", "VRStereoOptimizations/", "ReverseZ/", "Upscaling/FoveatedRender/",
               "Upscaling/ClearHMDMaskCS.hlsl", "Effects11/EyeCropCopy")
    for (source, profile, entry), variants in sorted(jobs.items()):
        if (source, profile, entry) in covered or (runtime != "VR" and source.startswith(vr_only)):
            continue
        for variant in sorted(variants):
            if runtime != "VR" and "VR" in variant:
                continue
            defines = {name: value for name, _, value in (d.partition("=") for d in variant)}
            add(source, profile, defines, entry=entry)


def default_standalone_requests(requests: list, runtime: str, source_root: Path, enabled: set, utility: set) -> list:
    """Include boot-loaded Physical Sky shaders, shadow variants, and runtime-specific requests."""
    result = physical_sky_shader_requests(source_root, runtime)
    for request in requests:
        if request["kind"] != "standalone" or request["source"] != "ScreenSpaceShadows/RaymarchCS.hlsl":
            result.append(request)
            continue
        # ScreenSpaceShadows::GetScaledSampleCount quantizes flat resolution and uses whole waves in VR.
        maximum = math.ceil(MAX_SHADOW_SAMPLE_MULTIPLIER * 60 * D3D11_MAX_TEXTURE_DIMENSION / math.sqrt(1920 * 1080) / 8) * 8
        sample_counts = range(64, MAX_SHADOW_SAMPLE_MULTIPLIER * 64 + 1, 64) if runtime == "VR" else range(8, maximum + 1, 8)
        for count in sample_counts:
            for right in ([False, True] if runtime == "VR" else [False]):
                defines = dict(request["defines"])
                defines["SAMPLE_COUNT"] = str(count)
                if right:
                    defines["RIGHT"] = ""
                result.append({**request, "defines": sorted(defines.items())})

    directories = list(shader_directories(source_root, "aio"))
    config_path = source_root / ".github/configs/runtime-shader-variants.json"
    sweep = json.loads(config_path.read_text(encoding="utf-8")) if config_path.is_file() else {}

    def add(source, profile, *variants, entry="main"):
        if not any((directory / source).is_file() for directory in directories):
            return
        stage = {"ps_5_0": "PSHADER", "vs_5_0": "VSHADER", "cs_5_0": compute_stage_define(source_root),
                 "gs_5_0": "GEOMETRYSHADER", "hs_5_0": "HULLSHADER", "ds_5_0": "DOMAINSHADER"}[profile]
        for variant in variants or ({},):
            defines = {**variant, stage: "", "WINPC": "", "DX11": ""}
            result.append({"kind": "standalone", "runtime": runtime, "source": source, "profile": profile,
                           "entryPoint": entry, "flags": DEFAULT_STANDALONE_FLAGS, "defines": sorted(defines.items())})

    # Standalone shadow shaders use the corresponding Utility descriptor's technique macros.
    windows = "InteriorSun" in enabled and "InteriorSun/WindowShadow.hlsl" in sweep.get("variants", {})
    config = source_root / ".github/configs" / CONFIGS[runtime].name
    if config.is_file():
        for source, key in cache_shader_permutations(config, runtime).values():
            if key.startswith("Utility:Vertex:") and "RENDER_SHADOWMAP_PB " in key:
                add(source, "gs_5_0", engine_macros(key) | dict.fromkeys(utility))
            if (windows and key.startswith("Utility:") and "RENDER_SHADOWMAP_PB " not in key
                    and "RENDER_SHADOWMASK" not in key and ("RENDER_SHADOWMAP " in key or "RENDER_DEPTH " in key)):
                entry = "ClipWindowCaster" if key.startswith("Utility:Vertex:") else "main"
                add(source, "ps_5_0", engine_macros(key) | dict.fromkeys(utility) | {"INTERIOR_WINDOW_CASTER": "1"}, entry=entry)
    if windows:
        add("Utility.hlsl", "ps_5_0", {"INTERIOR_WINDOW_PANE": "1", "RENDER_SHADOWMAP": "1",
            "TEXTURE": "1", "ALPHA_TEST": "1", "SHADOWFILTER": "0", "SHADOWSPLITCOUNT": "3"})

    add("Upscaling/CameraMotionVectorsPS.hlsl", "ps_5_0")
    add("Upscaling/EncodeTexturesCS.hlsl", "cs_5_0", {"DEPTH_OUTPUT": ""})
    for method in ("DLSS", "FSR"):
        add("Upscaling/EncodeTexturesCS.hlsl", "cs_5_0", {method: ""}, {method: "", "DEPTH_OUTPUT": ""})
    add("TerrainBlending/DepthBlend.hlsl", "cs_5_0", {}, {"MERGE": ""})
    add("SubsurfaceScattering/DiffuseExtractionCS.hlsl", "cs_5_0", {}, {"BURLEY": ""})
    add("SubsurfaceScattering/SeparableSSSCS.hlsl", "cs_5_0", {}, {"HORIZONTAL": ""}, {"BURLEY": ""})
    add("Upscaling/CompositeRainCS.hlsl", "cs_5_0")
    add("Screenshot/CompositeCS.hlsl", "cs_5_0")
    if "PostProcessing" in enabled:
        post_processing_requests(add, sweep.get("variants", {}))
    add("Effects11/CopyPS.hlsl", "ps_5_0", {"BROADCAST_FIRST_TEXEL": ""})
    add("UnderwaterFogToDepthOfField.hlsl", "vs_5_0")
    add("UnderwaterFogToDepthOfField.hlsl", "ps_5_0")
    for entry in ("UpdateField", "UpdateAmbientField"):
        add("TreeWindSpringCS.hlsl", "cs_5_0", entry=entry)
    add("LightLimitFix/ShadowDepthWarp.hlsl", "cs_5_0")
    add("LightLimitFix/ShadowDepthWarp.hlsl", "ps_5_0")

    feature_defines = feature_define_map(source_root)

    def loaded(*features):
        return {feature_defines[name]: "" for name in features if name in enabled}

    illumination = raytraced_illumination_available(source_root, runtime)
    if illumination:
        add("DX12NativeScene/PrepareIllumination.hlsl", "cs_5_0", {}, {"TERRAIN_BLENDING": None})
        grass = {"ILLUMINATION_GRASS": None}
        add("DX12NativeScene/DeformIllumination.hlsl", "cs_5_0", {}, {"TREE_WIND": None},
            grass, grass | {"GRASS_COLLISION": None})

    composite = dict.fromkeys(loaded("DynamicCubemaps", "ImageBasedLighting", "TerrainBlending"))
    if "ScreenSpaceGI" in enabled:
        composite["SSGI"] = None
        screen_space_gi_requests(add, runtime)
    if runtime == "VR":
        composite["FRAMEBUFFER"] = None
    for scene in ({"INTERIOR": None}, dict.fromkeys(loaded("Skylighting", "PhysicalSky"))):
        add("DeferredCompositeCS.hlsl", "cs_5_0", composite | scene)
        if illumination:
            add("DeferredCompositeCS.hlsl", "cs_5_0", illumination_defines(composite) | scene)
        if "ScreenSpaceGI" in enabled:
            add("DeferredCompositeCS.hlsl", "cs_5_0", composite | scene | {"SSGI_AO_ONLY": None})
            add("DeferredCompositeCS.hlsl", "cs_5_0", composite | scene | {"SSGI_SPECULAR": None})

    shadows = loaded("TerrainShadows", "CloudShadows")
    if "Effects11" in enabled:
        add("Effects11/RaymarchVolumetricRaysPS.hlsl", "ps_5_0", dict.fromkeys(shadows | loaded("LODShadows")))
        add("Effects11/BlurVolumetricRaysCS.hlsl", "cs_5_0", {}, {"HORIZONTAL": None})
        add("Effects11/SunRaysPS.hlsl", "ps_5_0", {"MASK": None} | dict.fromkeys(loaded("CloudShadows")),
            {"BLUR": None}, {"COMPOSITE": None})
    if "SnowDeformation" in enabled:
        for program in ("UpdateCS", "BlanketCS"):
            add(f"SnowDeformation/SnowDeformation{program}.hlsl", "cs_5_0", loaded("Skylighting", "SnowCover"))
        depth = [{"DEPTH_ONLY": ""}]
        if runtime == "VR":
            depth.append({"DEPTH_ONLY": "", "SD_STOCK_DEPTH": ""})
        for stage in ("hs", "ds"):
            add(f"SnowDeformation/SnowDeformation{stage.upper()}.hlsl", stage + "_5_0", {}, *depth)
    particle_lighting = shadows | loaded("ImageBasedLighting", "Skylighting", "ExponentialHeightFog", "PhysicalSky", "VolumetricShadows")
    for name in ("PhysicalSnow", "PhysicalLeaves"):
        if name in enabled:
            add(f"{name}/{name}Shared.hlsl", "ps_5_0", particle_lighting, entry="PSMain")
    if "PhysicalBlood" in enabled:
        blood = particle_lighting | loaded("Effects11")
        airborne = blood | {"AIRBORNE_PASS": ""}
        ribbon = airborne | {"RIBBON_PASS": ""}
        splat = blood | {"SPLAT_PASS": "", "OWNED_SPLAT_STORAGE": ""}
        add("PhysicalBlood/PhysicalBloodShared.hlsl", "vs_5_0", airborne, splat, entry="VSMain")
        add("PhysicalBlood/PhysicalBloodShared.hlsl", "vs_5_0", ribbon, entry="RibbonVSMain")
        add("PhysicalBlood/PhysicalBloodShared.hlsl", "ps_5_0", airborne, ribbon, splat, entry="PSMain")
    if "ScreenSpacePhysicalParticles" in enabled:
        particles = "ScreenSpacePhysicalParticles"
        add(f"{particles}/Fields/WindFieldUpdateCS.hlsl", "cs_5_0", {"SSPP_CORE_WIND": ""} if "Wind" in enabled else {}, entry="Main")
        snow_transport = {"PhysicalSnow", "SnowDeformation"} <= enabled
        add(f"{particles}/Core/ParticleEmissionCS.hlsl", "cs_5_0", {"SSPP_SNOW_TRANSPORT": "1"} if snow_transport else {}, entry="EmitMain")
        add(f"{particles}/NativeParticles/NativeParticleRender.hlsl", "ps_5_0", loaded("ExponentialHeightFog", "Effects11"), entry="PSMain")
        for entry in ("VisibleMain", "SettledMain", "SettledDispatchMain"):
            add(f"{particles}/ParticlePointLightCS.hlsl", "cs_5_0", loaded("LightLimitFix", "Effects11"), entry=entry)
    if "ExponentialHeightFog" in enabled:
        scattering = shadows | loaded("LightLimitFix", "LODShadows", "PhysicalSky")
        for grid in ({}, {"VOLUMETRIC_FOG_FAR_GRID": ""}):
            add("ExponentialHeightFog/VolumetricFogMaterialCS.hlsl", "cs_5_0", grid)
            add("ExponentialHeightFog/VolumetricFogIntegrationCS.hlsl", "cs_5_0", grid)
            add("ExponentialHeightFog/VolumetricFogConservativeDepthCS.hlsl", "cs_5_0", grid, grid | {"GROUP_REDUCE": ""})
            add("ExponentialHeightFog/VolumetricFogLightScatteringCS.hlsl", "cs_5_0", grid | scattering)
    if "ViewAtmosphere" in enabled:
        atmosphere = loaded("PhysicalSky", "ExponentialHeightFog")
        add("ViewAtmosphere/Composite.cs.hlsl", "cs_5_0",
            atmosphere | loaded("ImageBasedLighting", "DynamicCubemaps", "ExtendedHorizon"))
        if "PhysicalSky" in enabled:
            reflection = atmosphere | shadows
            add("ViewAtmosphere/LightScattering.cs.hlsl", "cs_5_0", reflection | loaded("LightLimitFix"))
            add("ViewAtmosphere/Integrate.cs.hlsl", "cs_5_0", loaded("PhysicalSky"))
            add("ViewAtmosphere/Reflection.cs.hlsl", "cs_5_0", reflection, reflection | {"REFLECTION_SKY_SH": ""})

    if runtime == "VR":
        add("ScreenSpaceShadows/StereoSyncCS.hlsl", "cs_5_0", {"FRAMEBUFFER": "", "TERRAIN_BLENDING": ""})
        add("Upscaling/ClearHMDMaskCS.hlsl", "cs_5_0")
        add("Effects11/EyeCropCopyPS.hlsl", "ps_5_0")
        add("Effects11/EyeCropCopyDepthPS.hlsl", "ps_5_0")
        add("VR/DynamicNearClipCS.hlsl", "cs_5_0")
        for debug in ({}, {"DEBUG_BACKCHECK": ""}, {"DEBUG_BLEND_WEIGHT": ""}, {"DEBUG_EDGE_DETECTION": ""}):
            add("VR/StereoBlendCS.hlsl", "cs_5_0", {"FRAMEBUFFER": ""} | debug)
        # Stereo classification passes nullptr, which hashes differently from an empty macro value.
        framebuffer = {"FRAMEBUFFER": None}
        add("VRStereoOptimizations/StencilCS.hlsl", "cs_5_0", framebuffer,
            framebuffer | {"DEBUG_DEPTH_MAP": None}, framebuffer | {"CLASSIFY_WITH_HISTORY": None})
        for program in ("DepthScatterCS", "GBufferFillCS", "UnrepairableMaskCS"):
            add(f"VRStereoOptimizations/{program}.hlsl", "cs_5_0", framebuffer)
        add("VRStereoOptimizations/StencilWriteVS.hlsl", "vs_5_0")
        add("VRStereoOptimizations/StencilWritePS.hlsl", "ps_5_0")
        add("VRStereoOptimizations/DepthFillPS.hlsl", "ps_5_0")
    if sweep:
        add_runtime_programs(add, result, source_root, runtime, directories, sweep)
    return result


def extra_shader_requests(source_root: Path, runtime: str) -> dict:
    """Resolve live-captured additional engine and standalone requests for the default profile."""
    path = source_root / ".github/configs/shader-cache-inputs.json"
    if not path.is_file():
        return {}
    capture = json.loads(path.read_text(encoding="utf-8"))
    if capture.get("schemaVersion") != 1 or capture.get("runtime") not in ("SE", "VR"):
        raise ValueError("Invalid shader-cache input capture")
    captured_runtime = capture["runtime"]
    strip, include, disabled = profile_strip_defines(source_root, "aio", runtime)
    static = static_feature_defines(source_root)
    option_defaults, option_names = default_feature_option_defines(source_root)
    global_defines = default_reverse_z_defines(source_root)
    excluded_sources = set()
    unsupported = unsupported_runtime_features(source_root, runtime)
    for directory in (source_root / "features").iterdir():
        if any(ini.stem in unsupported for ini in directory.glob("Shaders/Features/*.ini")):
            excluded_sources.update(file.relative_to(directory / "Shaders").as_posix()
                                    for file in (directory / "Shaders").rglob("*.hlsl"))
    requests = {}
    utility = static.get("Utility", set()) - strip
    for original in default_standalone_requests(capture["requests"], runtime, source_root, include - disabled, utility):
        request = dict(original)
        source = request["source"]
        if Path(source).is_absolute() or ":" in source or ".." in Path(source).parts or "\\" in source:
            raise ValueError(f"Unsafe captured shader source: {source}")
        if source in excluded_sources:
            continue
        if request["kind"] == "standalone":
            if request["flags"] != DEFAULT_STANDALONE_FLAGS:
                raise ValueError("Captured standalone shaders must use default release disk-cache flags")
            defines = {name: value for name, value in request["defines"]
                       if name not in {"VR", "REVERSE_Z"} and name not in _COMPILE_ONLY_DEFINES - _SHADER_STAGES.keys()}
            if runtime == "VR":
                defines["VR"] = ""
            defines.update(dict.fromkeys(global_defines, ""))
            request["defines"] = sorted(defines.items())
            digest = standalone_compile_key(source, request["entryPoint"], request["profile"],
                                            request["flags"], request["defines"])
            suffix = {"vs": ".vso", "ps": ".pso", "gs": ".gso"}.get(request["profile"].split("_", 1)[0], ".cso")
            relative = (Path(source).parent / f"{Path(source).name}.{request['entryPoint']}.{digest}{suffix}").as_posix()
            request["key"] = "standalone:" + digest
        elif request["kind"] == "engine":
            stage = request["stage"]
            stage_define = {"Vertex": "VSHADER", "Pixel": "PSHADER", "Compute": compute_stage_define(source_root)}[stage]
            names = engine_macros(request["key"])
            names.pop("REVERSE_Z", None)
            for name in strip | option_names:
                names.pop(name, None)
            declared = global_defines | static.get(request["type"], set())
            if request["type"] != "Utility":
                declared |= static.get("*", set())
            names.update({name: None for name in declared - strip if name not in names})
            for option in options_for_features(set(names), option_defaults):
                name, _, value = option.partition("=")
                names[name] = value or None
            request["key"] = engine_shader_key(request["shader"], stage, names)
            request["defines"] = sorted(names.items()) + [(stage_define, None)]
            if runtime == "VR":
                request["defines"].append(("VR", None))
            request["entryPoint"] = "main"
            request["profile"] = {"Vertex": "vs_5_0", "Pixel": "ps_5_0", "Compute": "cs_5_0"}[stage]
            relative = request["path"]
            if runtime != captured_runtime and request["type"] == "ImageSpace":
                descriptor = int(Path(relative).stem, 16)
                source_index, target_index = (0, 1) if captured_runtime == "SE" else (1, 0)
                mapped = next((pair[target_index] for pair in IMAGESPACE_DIRS if pair[source_index] == descriptor), None)
                if mapped is None and descriptor < 256:
                    raise ValueError(f"No runtime descriptor mapping for captured shader {relative}")
                if mapped is not None:
                    relative = f"{request['shader']}/{mapped:X}{Path(relative).suffix}"
        else:
            raise ValueError("Unknown captured shader request kind")
        if Path(relative).is_absolute() or ":" in relative or ".." in Path(relative).parts:
            raise ValueError(f"Unsafe captured shader cache path: {relative}")
        if relative in requests:
            inputs = ("source", "entryPoint", "profile", "flags", "defines", "key")
            if any(requests[relative].get(field) != request.get(field) for field in inputs):
                raise ValueError(f"Conflicting captured shader requests: {relative}")
        requests[relative] = request
    return requests


NATIVE_LLF_CACHE_SUFFIX = "-NativeLLF-Od"
ILLUMINATION_VERTEX_SUFFIX = "-NativeLLF-RTGI"
ILLUMINATION_CACHE_SUFFIX = ILLUMINATION_VERTEX_SUFFIX + "-Od"


def native_llf_cache_path(relative: str, illumination: bool = False) -> str:
    path = Path(relative)
    suffix = ILLUMINATION_CACHE_SUFFIX if illumination else NATIVE_LLF_CACHE_SUFFIX
    return (path.parent / (path.stem + suffix + path.suffix)).as_posix()


def native_llf_blob(path: Path) -> bool:
    return path.stem.endswith((NATIVE_LLF_CACHE_SUFFIX, ILLUMINATION_CACHE_SUFFIX))


def raytraced_illumination_available(source_root: Path, runtime: str) -> bool:
    return runtime == "SE" and (source_root / "src/Features/DX12/RaytracedIllumination.cpp").is_file()


def illumination_defines(names: dict) -> dict:
    replaced = {"DYNAMIC_CUBEMAPS", "ENABLESSR", "SSGI", "SSGI_AO_ONLY", "SSGI_SPECULAR"}
    return {name: value for name, value in names.items() if name not in replaced} | {"RAYTRACED_ILLUMINATION": "1"}


def native_llf_available(source_root: Path, runtime: str) -> bool:
    return runtime == "SE" and (source_root / "src/Features/NativeLLF/NativeLightingFeature.cpp").is_file()


def native_llf_defines(names: dict, illumination: bool) -> dict:
    names = names | {"LIGHT_LIMIT_FIX": None, "NATIVE_LLF": "1"}
    return illumination_defines(names) if illumination else names


def native_llf_key(key: str, illumination: bool = False) -> str:
    names = native_llf_defines(engine_macros(key), illumination)
    return engine_shader_key(key.split(":", 1)[0], "Pixel", names)


ILLUMINATION_VERTEX_RULES = {
    "Lighting": ({"ENVMAP", "SKINNED", "VC"}, {"MULTI_LAYER_PARALLAX", "TRUE_PBR"}),
    "Effect": ({"TEXTURE", "VC"}, {"SKINNED", "MSN_SPU_SKINNED", "STRIP_PARTICLES", "MEMBRANE", "BLOOD", "LIGHTING",
                                  "PROJECTED_UV", "MULTBLEND", "MULTBLEND_DECAL", "SKY_OBJECT", "MOTIONVECTORS_NORMALS"}),
}


def illumination_vertex_requests(permutations: dict) -> dict:
    """Keep the optimized vertex variants selected by DX12Control separate from the shared cache."""
    requests = {}
    for relative, (source, key) in permutations.items():
        if not relative.endswith(".vso"):
            continue
        shader = key.partition(":")[0]
        if shader not in ILLUMINATION_VERTEX_RULES or source != f"{shader}.hlsl" or not key.startswith(f"{shader}:Vertex:"):
            continue
        required, excluded = ILLUMINATION_VERTEX_RULES[shader]
        names = engine_macros(key)
        if not required <= names.keys() or excluded & names.keys():
            continue
        names = illumination_defines(names | {"LIGHT_LIMIT_FIX": None})
        path = Path(relative)
        if path.stem.endswith(ILLUMINATION_VERTEX_SUFFIX):
            continue
        target = path.with_stem(path.stem + ILLUMINATION_VERTEX_SUFFIX).as_posix()
        requests[target] = {"kind": "engine", "type": shader, "stage": "Vertex", "source": source,
                            "entryPoint": "main", "profile": _PROFILE_BY_STAGE["VSHADER"],
                            "key": engine_shader_key(shader, "Vertex", names),
                            "defines": sorted(names.items()) + [("VSHADER", None)]}
    return requests


def native_llf_candidate(relative: str, source: str) -> bool:
    path = Path(relative)
    return source == "Lighting.hlsl" and path.parent.as_posix() == "Lighting" and path.suffix == ".pso" and not native_llf_blob(path)


def native_llf_modes(source_root: Path, runtime: str) -> tuple:
    if not native_llf_available(source_root, runtime):
        return ()
    return (False, True) if raytraced_illumination_available(source_root, runtime) else (False,)


def add_native_lighting(permutations: dict, source_root: Path, runtime: str) -> None:
    modes = native_llf_modes(source_root, runtime)
    if True in modes:
        for path, request in illumination_vertex_requests(permutations).items():
            permutations[path] = (request["source"], request["key"])
    for relative, (source, key) in list(permutations.items()):
        if native_llf_candidate(relative, source):
            for illumination in modes:
                path = native_llf_cache_path(relative, illumination)
                permutations[path] = (source, native_llf_key(key, illumination))


def profile_shader_permutations(config: Path, runtime: str, requests: dict) -> dict:
    """Combine the validation matrix with separately captured cache coverage."""
    permutations = cache_shader_permutations(config, runtime)
    for relative, request in requests.items():
        permutation = (request["source"], request["key"])
        if relative in permutations and permutations[relative] != permutation:
            raise ValueError(f"Captured shader conflicts with validation matrix: {relative}")
        permutations[relative] = permutation
    return permutations


def release_shader_permutations(config: Path, runtime: str, source_root: Path) -> dict:
    permutations = profile_shader_permutations(config, runtime, extra_shader_requests(source_root, runtime))
    add_native_lighting(permutations, source_root, runtime)
    return permutations


def capture_shader_inputs(log: Path, output: Path) -> None:
    """Generate supplementary cache coverage from the runtime's structured debug records."""
    records = [json.loads(line.split("ShaderCacheInput ", 1)[1]) for line in
               log.read_text(encoding="utf-8-sig", errors="replace").splitlines() if "ShaderCacheInput " in line]
    runtimes = {record["runtime"] for record in records}
    if len(runtimes) != 1:
        raise ValueError("Capture must contain exactly one live runtime")
    runtime = runtimes.pop()
    strip, _, _ = profile_strip_defines(REPO, "aio", runtime)
    with tempfile.TemporaryDirectory() as directory:
        config = filter_profile_defines(CONFIGS[runtime], Path(directory) / "profile.yaml", strip)
        base = cache_shader_permutations(config, runtime)
        add_native_lighting(base, REPO, runtime)
    requests = {}
    for record in records:
        if record["kind"] == "standalone":
            if record["flags"] not in (3, DEFAULT_STANDALONE_FLAGS):
                raise ValueError("Capture uses nondefault compiler flags or has disk caching disabled")
            record["flags"] = DEFAULT_STANDALONE_FLAGS
            record["defines"] = [[name, value] for name, value in record["defines"]
                                 if name not in _COMPILE_ONLY_DEFINES - _SHADER_STAGES.keys()]
        if record["kind"] == "engine" and record["path"] in base:
            if base[record["path"]] != (record["source"], record["key"]):
                raise ValueError(f"Live feature profile differs from the release profile: {record['path']}")
            continue
        identity = json.dumps(record, sort_keys=True)
        requests[identity] = record
    output.parent.mkdir(parents=True, exist_ok=True)
    output.write_text(json.dumps({"schemaVersion": 1, "runtime": runtime,
                                 "requests": [requests[key] for key in sorted(requests)]}, indent=2) + "\n", encoding="utf-8")
    print(f"Captured {len(requests)} supplementary shader requests -> {output}")


# Existing FXC diagnostics on standalone programs compiled with the runtime's release flags.
STANDALONE_WARNINGS = {
    ("ExponentialHeightFog/VolumetricFogLightScatteringCS.hlsl", "main"): "X4714",
    ("ExtendedMaterials/HeightPyramid.cs.hlsl", "main"): "X3556",
    ("PostProcessing/HistogramAutoExposure/histogram.cs.hlsl", "CS_Average"): "X4714",
    ("PostProcessing/PhysicalGlare/aperture.cs.hlsl", "CS_Aperture"): "X3556",
    ("PostProcessing/PhysicalGlare/fft.cs.hlsl", "CS_FFT"): "X3078",
    ("PostProcessing/PhysicalGlare/psf.cs.hlsl", "CS_ChromaticBlur"): "X4122",
    ("ScreenSpaceShadows/LocalContactCS.hlsl", "main"): "X3557",
    ("ViewAtmosphere/LightScattering.cs.hlsl", "main"): "X3571",
}
COLOR_GRADING_POW_WARNINGS = {
    "ACESTonemap", "FrostbiteTonemap", "LottesFilmic", "MelonTonemap", "OpenDRTTransform", "PsychoVTonemap",
    "UchimuraFilmic",
}


def known_early_return_warning(source: str, diagnostic: str) -> bool:
    """FXC flags these fully assigned return values when it inlines the early exits."""
    if source.startswith("SnowDeformation/"):
        return (("MaterialCoverage.hlsli(" in diagnostic and diagnostic.endswith("(SDInitialBlanketHeight)")) or
                ("Common.hlsli(" in diagnostic and diagnostic.endswith("(BlanketSampleAt)")))
    if source.startswith("ScreenSpacePhysicalParticles/Fields/WindField"):
        return "WindFieldCascade.hlsli(" in diagnostic and diagnostic.endswith(("(LoadCascadeVelocity)", "(LoadCascadeSolid)"))
    if source == "ViewAtmosphere/LightScattering.cs.hlsl":
        return "LightScattering.cs.hlsl(" in diagnostic and diagnostic.endswith(("(IsCellHidden)", "(GetUpdateInterval)"))
    return False


def affected_shader_sources(shaders: Path, changed_list: Path, label: str) -> tuple:
    """Return (sources that changed or include a change, changed paths); sources is None when that is unprovable."""
    from hlslkit.include_graph import build_include_graph, compute_affected_files, normalize_rel
    sys.path.insert(0, str(Path(__file__).parent))
    from validate_changed_shaders import classify_changes, read_changed_list_file

    try:
        changed = read_changed_list_file(changed_list)
    except (OSError, UnicodeDecodeError) as error:
        print(f"{label}: cannot read the changed-file list ({error}); compiling every shader")
        return None, []
    if not changed or PHYSICAL_SKY_PROGRAMS in changed:
        return None, changed
    files, reason = classify_changes(changed)
    print(f"{label}: {reason}")
    if files is None:
        return None, changed
    graph = build_include_graph(str(shaders))
    if any(normalize_rel(file) not in graph for file in files):
        print(f"{label}: a changed shader is not in the staged tree; compiling every shader")
        return None, changed
    return compute_affected_files(graph, files), changed


def affected_extra_requests(requests: dict, shaders: Path, changed_list: Path) -> dict:
    """Keep the requests whose source or transitive include changed, or all of them when that is unprovable."""
    from hlslkit.include_graph import normalize_rel

    affected, _ = affected_shader_sources(shaders, changed_list, "Supplementary selection")
    if affected is None:
        return requests
    return {relative: request for relative, request in requests.items()
            if normalize_rel(request["source"]) in affected}


def group_identical_compiles(commands: list, jobs: int) -> list:
    """Group the indices of fxc commands whose preprocessed source and remaining arguments match.

    Each command is [fxc, options..., source]. One that fails to preprocess keeps a group of its own.
    """
    ungrouped = [[index] for index in range(len(commands))]
    try:
        from hlslkit import dedupe
    except ImportError:
        print("hlslkit.dedupe is not installed; compiling every variant")
        return ungrouped
    if len(commands) < 2:
        return ungrouped

    def preprocess(task):
        index = task[2]
        fxc, *options, source = commands[index]
        macros, identity = [], [source]
        remaining = iter(options)
        for option in remaining:
            if option[1:] == "I":
                macros += [option, next(remaining)]
            elif option[1:] == "Fo":
                next(remaining)
            elif option[1:2] == "D":
                macros.append(option)
            else:
                identity.append(option)
        output = Path(directory) / f"{index}.hlsl"
        result = subprocess.run([fxc, "/P", str(output), *macros, source], capture_output=True, text=True)
        if result.returncode or not output.is_file():
            return None
        text = output.read_text(encoding="utf-8", errors="surrogateescape")
        output.unlink()
        return "\n".join([*identity, text])

    with tempfile.TemporaryDirectory() as directory:
        # The identity line carries the profile and flags, so the key's own stage and level stay constant.
        groups, _ = dedupe.group_variants([("", "CSHADER", index) for index in range(len(commands))], preprocess,
                                          optimization_level="", force_partial_precision=False, max_workers=jobs)
    return groups


def compile_distinct(commands: list, destinations: list, compile_one, jobs: int) -> tuple:
    """Run compile_one(index) once per distinct command and copy its blob to the duplicates.

    Returns (failures, index groups that shared a compile)."""
    groups = group_identical_compiles(commands, jobs)

    def compile_group(group):
        failure = compile_one(group[0])
        if not failure:
            for index in group[1:]:
                shutil.copyfile(destinations[group[0]], destinations[index])
        return failure

    with ThreadPoolExecutor(max_workers=jobs) as pool:
        return [failure for failure in pool.map(compile_group, groups) if failure], groups


def compile_extra_shaders(cache: Path, shaders: Path, runtime: str, fxc: str, jobs: int,
        changed_list: Path = None, extra_timings: Path = None, config: Path = None) -> None:
    """Compile the missing engine permutations and standalone feature shaders with release flags."""
    requests = extra_shader_requests(REPO, runtime)
    config = config or cache / "CompileConfig.yaml"
    if config.is_file() and True in native_llf_modes(REPO, runtime):
        vertices = {path: req for path, req in requests.items() if path.endswith(".vso") and req.get("key")}
        requests |= illumination_vertex_requests(profile_shader_permutations(config, runtime, vertices))
    if changed_list:
        total = len(requests)
        requests = affected_extra_requests(requests, shaders, changed_list)
        print(f"{runtime}: {len(requests)}/{total} supplementary shaders selected")
    elapsed_ms = {}
    items = list(requests.items())
    destinations = [cache / relative for relative in requests]
    include_dirs = unoptimized_include_dirs(shaders)

    def build_command(item, destination):
        relative, request = item
        destination.parent.mkdir(parents=True, exist_ok=True)
        native = native_llf_blob(destination)
        if skips_optimization(relative) and not native:
            identity = permutation_identity(request["source"], request_defines(request))
            return _fxc_command(fxc, _STAGE_BY_CLASS[request["stage"]], identity, destination, include_dirs) + [
                str(shaders / request["source"])]
        command = [fxc, "/nologo", "/T", request["profile"], "/E", request["entryPoint"],
                   "/Od" if native else "/O3", "/Ges", "/Vd", "/I", str(shaders), "/Fo", str(destination)]
        for name, value in request["defines"]:
            # FXC consumes the next argument when an empty macro ends immediately after '='.
            command.append("/D" + (name if value is None else f"{name}={value or ' '}"))
        return command + [str(shaders / request["source"])]

    def timing_key(relative, request):
        return relative if request["kind"] == "standalone" else f"{request['type']}:{request['stage']}:{Path(relative).stem}"

    commands = [build_command(item, destination) for item, destination in zip(items, destinations)]

    def compile_one(index):
        relative, request = items[index]
        unoptimized = skips_optimization(relative) or native_llf_blob(destinations[index])
        start = time.perf_counter()
        result = subprocess.run(commands[index], capture_output=True, text=True)
        elapsed_ms[index] = round((time.perf_counter() - start) * 1000)
        diagnostics = result.stdout + result.stderr
        warnings = set()
        for match in re.finditer(r"^.*warning (X\d+):.*$", diagnostics, re.MULTILINE):
            if match[1] == "X4000" and known_early_return_warning(request["source"], match[0]):
                print(f"{relative}: known FXC warning {match[0]}")
            else:
                warnings.add(match[1])
        known = STANDALONE_WARNINGS.get((request["source"], request["entryPoint"]))
        if (request["source"] == "PostProcessing/ColorGrading/colorgrading.hlsl"
                and dict(request["defines"]).get("TONEMAP_FUNC") in COLOR_GRADING_POW_WARNINGS):
            known = "X3571"
        accepted = _UNOPTIMIZED_ACCEPTED_WARNINGS if unoptimized else {"X1519", known}
        if result.returncode or warnings - accepted:
            return f"Supplementary shader failed release validation: {relative}\n{diagnostics}"
        if known in warnings:
            print(f"{relative}: known FXC warning {known}")
        return None

    failures, groups = compile_distinct(commands, destinations, compile_one, jobs)
    if failures:
        raise ValueError("\n".join(failures))
    if extra_timings:
        # The runtime shares identical engine compiles but runs every standalone one, so only the former cost zero.
        timings = {}
        for group in groups:
            engine = [index for index in group if items[index][1]["kind"] == "engine"]
            for index in group:
                timings[timing_key(*items[index])] = 0 if index in engine[1:] else elapsed_ms[group[0]]
        extra_timings.write_text(json.dumps(timings, sort_keys=True) + "\n", encoding="utf-8")
    print(f"{runtime}: compiled {len(requests)} supplementary cache shaders ({len(groups)} distinct)")


# /Od surfaces optimizer-dependent diagnostics the /O3 release gate never sees: X4000 reports a value
# the optimizer proved initialized. The /O3 leg stays --max-warnings 0, so these are accepted only
# here and the cache build remains the stricter of the two.
_UNOPTIMIZED_ACCEPTED_WARNINGS = {"X1519", "X4000"}
# Blobs recompiled to prove the earlier passes built the skipped stages with the runtime's /Od flags.
UNOPTIMIZED_VERIFY_SAMPLE = 16


def standalone_blob(relative_path: str, request: dict) -> bool:
    """Whether a cache path is a standalone feature shader rather than an engine permutation.

    Standalone blobs are named <source>.<entry>.<digest><suffix> and their descriptor slot holds a
    32-hex-digit key, while engine permutations are <Shader>/<descriptor:HEX><suffix>.
    """
    stem = Path(relative_path).stem
    _, _, digest = stem.rpartition(".")
    return len(digest) == 32 and all(char in "0123456789abcdef" for char in digest)


def unoptimized_permutation_requests(cache_dir: Path, config: Path, runtime: str) -> list:
    """The /Od permutations already present in the cache, plus the NativeLLF twin of each Lighting one.

    Reading them back off the cache rather than off CompileConfig.yaml also covers the supplementary
    engine permutations that --compile-extra writes, which that config never lists.
    """
    from hlslkit.compile_shaders import parse_shader_configs

    candidates = {}
    for source, stage, entry, defines in parse_shader_configs(str(config)):
        stage = _HLSLKIT_STAGES.get(stage, stage)
        shader_class, suffix = _SHADER_STAGES[stage]
        relative = f"{Path(source).stem}/{entry.rsplit(':', 1)[1]}{suffix}"
        candidates[relative] = (stage, permutation_identity(source, sorted(defines)))
    for relative, request in extra_shader_requests(REPO, runtime).items():
        if not standalone_blob(relative, request):
            # A captured engine request names the stage class; a config entry names the define.
            candidates[relative] = (_STAGE_BY_CLASS[request["stage"]], permutation_identity(
                request["source"], request_defines(request)))

    tasks = []
    modes = native_llf_modes(REPO, runtime)
    for relative, (stage, identity) in sorted(candidates.items()):
        if skips_optimization(relative) and (cache_dir / relative).is_file():
            tasks.append((stage, identity, cache_dir / relative))
            if native_llf_candidate(relative, identity["source"]):
                names = {name: value for name, _, value in (d.partition("=") for d in identity["defines"])}
                for illumination in modes:
                    defines = native_llf_defines(names, illumination)
                    native_identity = permutation_identity(identity["source"], sorted(
                        name + (f"={value}" if value else "") for name, value in defines.items()))
                    tasks.append((stage, native_identity, cache_dir / native_llf_cache_path(relative, illumination)))
    return tasks


def request_defines(request: dict) -> list:
    """A supplementary request's defines as NAME=VALUE strings."""
    return [f"{name}={value or ''}" for name, value in request["defines"]]


def unoptimized_include_dirs(shaders: Path) -> list:
    """Include directories of the /Od compiles: the shader root and each of its top-level directories."""
    return [str(shaders)] + [str(path) for path in sorted(shaders.iterdir()) if path.is_dir()]


def _fxc_command(fxc: str, stage: str, identity: dict, destination: Path, include_dirs: list) -> list:
    """The runtime's unoptimized compile, minus strictness and disk-cache validation."""
    command = [fxc, "/nologo", "/T", _PROFILE_BY_STAGE[stage], "/E", "main", "/Od",
               "/Fo", str(destination)]
    if native_llf_blob(destination):
        command.extend(("/Ges", "/Vd"))
    for directory in include_dirs:
        command.extend(("/I", directory))
    for define in identity["defines"]:
        name, _, value = define.partition("=")
        if name.upper() in _RELEASE_STRIPPED_DEFINES:
            continue
        # FXC consumes the next argument when an empty macro ends immediately after '='.
        command.append("/D" + (name if not value else f"{name}={value or ' '}"))
    return command


def compile_unoptimized_permutations(cache: Path, shaders: Path, runtime: str, fxc: str, jobs: int,
        config: Path = None) -> None:
    """Add the NativeLLF permutations and check the other /Od blobs against the runtime's compile.

    hlslkit-compile --skip-optimization and compile_extra_shaders already build the skipped stages with
    /Od. If either stopped, the runtime would reject or misuse those blobs, so a sample is recompiled
    and has to match byte for byte."""
    config = config or cache / "CompileConfig.yaml"
    if not config.is_file():
        raise ValueError("Compiled cache is missing CompileConfig.yaml")
    include_dirs = unoptimized_include_dirs(shaders)
    tasks = unoptimized_permutation_requests(cache, config, runtime)
    missing = [task for task in tasks if native_llf_blob(task[2])]
    present = [task for task in tasks if not native_llf_blob(task[2])]
    sample = random.Random(0).sample(present, min(UNOPTIMIZED_VERIFY_SAMPLE, len(present)))

    def build_command(task, destination):
        stage, identity, _ = task
        return _fxc_command(fxc, stage, identity, destination, include_dirs) + [str(shaders / identity["source"])]

    def compile_command(command, destination):
        result = subprocess.run(command, capture_output=True, text=True)
        diagnostics = result.stdout + result.stderr
        warnings = re.findall(r"^.*warning (X\d+):.*$", diagnostics, re.MULTILINE)
        if result.returncode or any(code not in _UNOPTIMIZED_ACCEPTED_WARNINGS for code in warnings):
            return (f"Unoptimized shader failed release validation: {destination}"
                    + "\n" + diagnostics)
        return None

    destinations = [task[2] for task in missing]
    commands = [build_command(task, task[2]) for task in missing]
    failures, groups = compile_distinct(
        commands, destinations, lambda index: compile_command(commands[index], destinations[index]), jobs)

    with tempfile.TemporaryDirectory() as directory:
        def verify(item):
            index, task = item
            fresh = Path(directory) / f"{index}{task[2].suffix}"
            failure = compile_command(build_command(task, fresh), task[2])
            if not failure and fresh.read_bytes() != task[2].read_bytes():
                failure = f"Cached shader does not match the runtime's /Od compile: {task[2]}"
            return failure

        with ThreadPoolExecutor(max_workers=jobs) as pool:
            failures += [failure for failure in pool.map(verify, enumerate(sample)) if failure]
    if failures:
        raise ValueError("\n".join(failures))
    print(f"{runtime}: compiled {len(missing)} NativeLLF permutations with /Od ({len(groups)} distinct); "
          f"verified {len(sample)} of {len(present)} other /Od permutations")


def global_digest_table(runtime: str) -> dict:
    """Per-permutation global digest input, keyed by whether the permutation skips optimization.

    Must mirror ShaderCache.cpp's GetGlobalDefinesDigest: one string is hashed, so the runtime tag
    and the optimization policy are concatenated, never combined as hashes."""
    from hlslkit.shader_digest import hash_string

    runtime_tag = "VR;" if runtime == "VR" else ""
    return {skips: hash_string(runtime_tag + (SKIPPED_OPTIMIZATION_TAG if skips else ""))
            for skips in (False, True)}


def shader_cache_manifest_entries(cache_dir: Path, shader_root: Path, runtime: str, config: Path) -> dict:
    """Hash remapped blobs using the release-profile config that compiled them."""
    from hlslkit.shader_digest import combine_hashes, compute_shader_content_digest, hash_string, to_hex

    if sys.platform != "win32":
        raise RuntimeError("Shader cache manifests require Windows to match the runtime's include sort order")
    permutations = release_shader_permutations(config, runtime, REPO)
    global_digests = global_digest_table(runtime)
    source_digests = {}
    entries = {}
    for blob in sorted(cache_dir.rglob("*")):
        if not blob.is_file() or blob.suffix not in BLOB_SUFFIXES:
            continue
        relative_path = blob.relative_to(cache_dir).as_posix()
        if relative_path not in permutations:
            raise ValueError(f"No compile configuration for cache blob {relative_path}")
        source, key = permutations[relative_path]
        skips = skips_optimization(relative_path)
        if (source, skips) not in source_digests:
            digest = compute_shader_content_digest(shader_root / source, shader_root)
            if digest is None:
                raise ValueError(f"Cannot hash shader source {source}")
            source_digests[(source, skips)] = combine_hashes(digest, global_digests[skips])
        source_digest = source_digests[(source, skips)]
        if key.startswith("standalone:"):
            digest = compute_shader_content_digest(shader_root / source, shader_root)
            # Standalone shaders name no engine shader type, so they never take the skipped
            # policy and their key already encodes the flag word.
            entries[relative_path] = to_hex(combine_hashes(digest, int(key.split(":", 1)[1], 16)))
        else:
            entries[relative_path] = to_hex(combine_hashes(source_digest, hash_string(key)))
    return entries


def write_shader_cache_manifest(cache_dir: Path, shader_root: Path, runtime: str, config: Path) -> None:
    """Write the runtime manifest for the inputs that produced these blobs."""
    from hlslkit.shader_digest import SCHEMA_VERSION, hash_bytes, to_hex

    entries = shader_cache_manifest_entries(cache_dir, shader_root, runtime, config)
    bytecode_hashes = {path: to_hex(hash_bytes((cache_dir / path).read_bytes())) for path in entries}
    (cache_dir / "Manifest.json").write_text(
        json.dumps({"schemaVersion": SCHEMA_VERSION, "entries": entries, "bytecodeHashes": bytecode_hashes},
                   sort_keys=True), encoding="utf-8")
    print(f"{runtime}: wrote {len(entries)} entries to cache manifest -> {cache_dir / 'Manifest.json'}")


def compile_input_record(cache_dir: Path, shaders: Path, runtime: str, config: Path) -> dict:
    """Bind the compiled bytecode to its source, defines, stage, and runtime."""
    entries = shader_cache_manifest_entries(cache_dir, shaders, runtime, config)
    if not entries:
        raise ValueError("Cannot record an empty compiled cache")
    return {"schemaVersion": 1, "runtime": runtime, "entries": {
        path: {"digest": digest, "bytecodeSha256": hashlib.sha256((cache_dir / path).read_bytes()).hexdigest()}
        for path, digest in entries.items()}}


def record_compile_inputs(cache_dir: Path, shaders: Path, runtime: str) -> None:
    """Record compile inputs immediately after the release-parity compiler pass."""
    config = cache_dir / "CompileConfig.yaml"
    if not config.is_file():
        raise ValueError("Compiled cache is missing CompileConfig.yaml")
    remap_imagespace_dirs(cache_dir, runtime)
    record = compile_input_record(cache_dir, shaders, runtime, config)
    (cache_dir / "CompileInputs.json").write_text(json.dumps(record, sort_keys=True), encoding="utf-8")
    print(f"{runtime}: recorded compile inputs for {len(record['entries'])} blobs")


def profile_strip_defines(source_root: Path, profile: str, runtime: str = "SE") -> tuple:
    """(strip_defines, include_stems, disabled_stems): defines absent from the target
    profile's runtime (non-AIO features + default-disabled), the manifest stems, and
    which of those stems a default install ships Enabled=false for (see write_info_ini)."""
    defines = feature_define_map(source_root)
    disabled = default_disabled_features(source_root) | DEFAULT_DISABLED_COMPANION_FEATURES | unsupported_runtime_features(source_root, runtime)
    all_stems = {p.stem for p in (source_root / "features").glob("*/Shaders/Features/*.ini")}
    include = aio_feature_stems(source_root) if profile == "aio" else all_stems
    excluded = (all_stems - include) | disabled
    strip = {defines[stem] for stem in excluded if defines.get(stem) and stem != "DX12"}
    return strip, include, disabled


def prune_non_cache_files(cache_dir: Path) -> None:
    """hlslkit may emit logs/sidecars; ship only DXBC blobs + Info.ini + Manifest.json."""
    keep_names = {"Info.ini", "Manifest.json"}
    for p in cache_dir.rglob("*"):
        if p.is_file() and p.suffix.lower() not in BLOB_SUFFIXES and p.name not in keep_names:
            p.unlink()
    for d in sorted((p for p in cache_dir.rglob("*") if p.is_dir()), reverse=True):
        if not any(d.iterdir()):
            d.rmdir()


def default_plugin_version(source_root: Path = None) -> str:
    """Derive Plugin::VERSION's dash form (X-Y-Z-0) from CMakeLists' project VERSION."""
    import re

    text = ((source_root or REPO) / "CMakeLists.txt").read_text(encoding="utf-8", errors="replace")
    m = re.search(r"project\s*\([^)]*?VERSION\s+(\d+)\.(\d+)\.(\d+)", text, re.IGNORECASE | re.DOTALL)
    if not m:
        raise SystemExit("cannot derive plugin version from CMakeLists.txt; pass --plugin-version")
    return "-".join(m.groups()) + "-0"


def finalize_existing(cache_dir: Path, shaders: Path, plugin_version: str, runtime: str, profile: str) -> int:
    """Turn a validation-produced compile dir into a shippable cache. The compile
    itself must have used the profile config (--emit-profile-config), so this only
    prunes sidecars, remaps ImageSpace dirs, and writes the profile manifest."""
    _, include, disabled = profile_strip_defines(REPO, profile, runtime)
    config = cache_dir / "CompileConfig.yaml"
    if not config.is_file():
        raise ValueError("Compiled cache is missing CompileConfig.yaml; rebuild it with its compile configuration")
    record_path = cache_dir / "CompileInputs.json"
    if not record_path.is_file():
        raise ValueError("Compiled cache is missing CompileInputs.json; rebuild it with a compile-time input record")
    remap_imagespace_dirs(cache_dir, runtime)
    recorded = json.loads(record_path.read_text(encoding="utf-8"))
    if recorded != compile_input_record(cache_dir, shaders, runtime, config):
        raise ValueError("Compiled cache inputs or bytecode changed since compilation; rebuild the cache")
    write_shader_cache_manifest(cache_dir, shaders, runtime, config)
    n = write_info_ini(cache_dir, shaders, plugin_version, runtime, include, disabled)
    prune_non_cache_files(cache_dir)
    blobs = sum(1 for p in cache_dir.rglob("*") if p.suffix in BLOB_SUFFIXES)
    print(f"{runtime}: finalized {blobs} cache blobs, Info.ini with {n} feature sections -> {cache_dir}")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--plugin-version", help='Plugin::VERSION string, e.g. "1-7-1-0" (default: derived from CMakeLists.txt)')
    mode = ap.add_mutually_exclusive_group()
    mode.add_argument("--stage-only", action="store_true", help="stage the profile's shaders under OUT/staged-shaders and exit")
    mode.add_argument("--finalize-existing", help="finalize an already-compiled cache dir (from CI shader validation) instead of compiling")
    mode.add_argument("--recompile-unoptimized", metavar="CACHE",
        help="add the NativeLLF /Od permutations to this cache and verify a sample of its other /Od blobs, then exit")
    mode.add_argument("--record-compile", help="record inputs immediately after compiling this cache dir for later finalization")
    ap.add_argument("--shader-dir", help="merged shader tree used for --record-compile/--finalize-existing (e.g. build/ALL/aio/Shaders)")
    ap.add_argument("--runtime", choices=["SE", "VR", "both"], default="both")
    ap.add_argument("--profile", choices=["aio", "full"], default="aio",
        help="feature profile the cache targets; aio = default install (the cache is INVALID once any extra feature is added)")
    ap.add_argument("--emit-profile-config", nargs=2, metavar=("IN", "OUT"),
        help="write a compile config with the profile's current feature defines and exit")
    ap.add_argument("--capture-inputs", nargs=2, metavar=("LOG", "OUT"),
        help="capture supplementary engine and standalone cache requests from a live debug log")
    ap.add_argument("--extra-timings", type=Path, help="write supplementary compile milliseconds by shader key")
    ap.add_argument("--compile-extra", metavar="CACHE",
        help="compile captured supplementary cache requests into an existing release cache")
    ap.add_argument("--changed-list-file",
        help="with --compile-extra, compile only requests affected by these repo-relative paths; empty => all")
    ap.add_argument("--print-skip-optimization", action="store_true",
                    help="print the hlslkit-compile arguments that build the /Od stages with /Od, then exit")
    ap.add_argument("--emit-skipped-stage-config", nargs=2, metavar=("IN", "OUT"),
                    help="write IN reduced to the /Od stages' permutations to OUT (for an /O3 check of them), then exit")
    ap.add_argument("--fxc", help="fxc.exe used for supplementary release shader compilation")
    ap.add_argument("--source-root", help="repo checkout to take shaders/configs/version from (default: this repo; use a release-tag checkout to seed an old release)")
    ap.add_argument("--out", default="dist/shader-cache", help="output root")
    ap.add_argument("--jobs", type=int, default=os.cpu_count() or 4)
    ap.add_argument("--skip-compile", action="store_true", help="stage + Info.ini only (plumbing test)")
    ap.add_argument("--check-aio-partition", metavar="CMAKE_LIST",
        help="verify this script's AIO partition matches CMake's emitted aio-features.txt, then exit")
    ap.add_argument("--check-default-disabled", metavar="FEATURE_VERSIONS_H",
        help="verify this script's default-disabled set matches a configured build's generated FeatureVersions.h, then exit")
    ap.add_argument("--check-default-disabled-stage-list", metavar="STAGE_LIST",
        help="cheaper sibling of --check-default-disabled: compares against a plain name list from "
             "cmake/emit-default-disabled-features.cmake (no configured build needed), then exit")
    ap.add_argument("--check-is-disabled-by-default-formula", action="store_true",
        help="verify src/Feature.h's IsDisabledByDefault() still has no IsCore() gate and no override elsewhere, then exit")
    args = ap.parse_args()
    if args.extra_timings and not args.compile_extra:
        ap.error("--extra-timings requires --compile-extra")
    args.jobs = max(1, args.jobs)

    global REPO, CONFIGS
    if args.source_root:
        REPO = Path(args.source_root).resolve()
        CONFIGS = {
            "SE": REPO / ".github/configs/shader-validation.yaml",
            "VR": REPO / ".github/configs/shader-validation-vr.yaml",
        }
    if args.check_aio_partition:
        return check_aio_partition(REPO, Path(args.check_aio_partition))
    if args.check_default_disabled:
        return check_default_disabled(REPO, Path(args.check_default_disabled))
    if args.check_default_disabled_stage_list:
        return check_default_disabled_stage_list(REPO, Path(args.check_default_disabled_stage_list))
    if args.check_is_disabled_by_default_formula:
        return check_is_disabled_by_default_formula(REPO)
    plugin_version = args.plugin_version or default_plugin_version()
    if args.capture_inputs:
        capture_shader_inputs(Path(args.capture_inputs[0]), Path(args.capture_inputs[1]))
        return 0
    if args.compile_extra:
        if not args.shader_dir or not args.fxc or args.runtime == "both":
            raise SystemExit("--compile-extra requires --shader-dir, --fxc and a single --runtime")
        compile_extra_shaders(Path(args.compile_extra), Path(args.shader_dir), args.runtime, args.fxc, args.jobs,
                              args.changed_list_file and Path(args.changed_list_file), args.extra_timings)
        return 0
    if args.print_skip_optimization:
        print(" ".join(skip_optimization_arguments()))
        return 0

    if args.emit_skipped_stage_config:
        filter_skipped_stages(Path(args.emit_skipped_stage_config[0]), Path(args.emit_skipped_stage_config[1]))
        print(f"skipped-stage config -> {args.emit_skipped_stage_config[1]}")
        return 0

    if args.emit_profile_config:
        strip, _, _ = profile_strip_defines(REPO, args.profile)
        filter_profile_defines(Path(args.emit_profile_config[0]), Path(args.emit_profile_config[1]), strip)
        print(f"profile config ({args.profile}) -> {args.emit_profile_config[1]}; stripped: {sorted(strip)}")
        return 0

    if args.recompile_unoptimized:
        if not args.shader_dir or not args.fxc or args.runtime == "both":
            raise SystemExit("--recompile-unoptimized requires --shader-dir, --fxc and a single --runtime")
        cache_dir = Path(args.recompile_unoptimized)
        config = cache_dir / "CompileConfig.yaml"
        if not config.is_file():
            raise ValueError("Cannot recompile unoptimized permutations: cache is missing CompileConfig.yaml")
        compile_unoptimized_permutations(cache_dir, Path(args.shader_dir), args.runtime, args.fxc, args.jobs)
        return 0
    if args.finalize_existing or args.record_compile:
        if not args.shader_dir or args.runtime == "both":
            raise SystemExit("--finalize-existing/--record-compile requires --shader-dir and a single --runtime")
        if args.record_compile:
            record_compile_inputs(Path(args.record_compile), Path(args.shader_dir), args.runtime)
            return 0
        return finalize_existing(Path(args.finalize_existing), Path(args.shader_dir), plugin_version, args.runtime, args.profile)

    out_root = Path(args.out)
    stage = out_root / "staged-shaders"
    stage_merged_shaders(stage, args.profile)
    print(f"staged merged shader tree: {stage}")
    if args.stage_only:
        return 0

    runtimes = ["SE", "VR"] if args.runtime == "both" else [args.runtime]
    for rt in runtimes:
        cache_dir = out_root / rt / "ShaderCache"
        cache_dir.mkdir(parents=True, exist_ok=True)
        if not args.skip_compile:
            strip, _, _ = profile_strip_defines(REPO, args.profile, rt)
            config = filter_profile_defines(CONFIGS[rt], out_root / f"config-{rt}.yaml", strip)
            cmd = [
                "hlslkit-compile",
                "--shader-dir", str(stage),
                "--output-dir", str(cache_dir),
                "--config", str(config),
                "--strip-debug-defines",
                "--optimization-level", "3",
                *skip_optimization_arguments(),
                "--suppress-warnings", "X1519",
                "--max-warnings", "0",
                "--dedupe",
                "--jobs", str(args.jobs),
            ]
            if args.fxc:
                cmd.extend(("--fxc", args.fxc))
            print("run:", " ".join(cmd))
            r = subprocess.run(cmd)
            if r.returncode != 0:
                print(f"hlslkit-compile failed for {rt} (exit {r.returncode})", file=sys.stderr)
                return r.returncode
            compiler = args.fxc or shutil.which("fxc")
            if extra_shader_requests(REPO, rt):
                if not compiler:
                    raise ValueError("Supplementary release cache compilation requires --fxc")
                compile_extra_shaders(cache_dir, stage, rt, compiler, args.jobs, config=config)
            prune_non_cache_files(cache_dir)
            remap_imagespace_dirs(cache_dir, rt)
            if skipped_permutation_present(cache_dir, config, rt):
                if not compiler:
                    raise ValueError("Unoptimized permutation compilation requires --fxc")
                compile_unoptimized_permutations(cache_dir, stage, rt, compiler, args.jobs, config)
            write_shader_cache_manifest(cache_dir, stage, rt, config)
        _, include, disabled = profile_strip_defines(REPO, args.profile, rt)
        n = write_info_ini(cache_dir, stage, plugin_version, rt, include, disabled)
        blobs = sum(1 for _ in cache_dir.rglob("*") if _.suffix in BLOB_SUFFIXES)
        print(f"{rt}: {blobs} cache blobs, Info.ini with {n} feature sections -> {cache_dir}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
