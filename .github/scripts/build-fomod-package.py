#!/usr/bin/env python3
"""Stage a FOMOD-wrapped AIO package: the plain AIO tree as required files,
plus each available shader cache as a mutually-exclusive optional install
step, so a mod manager installs only the cache matching the player's runtime
instead of the player having to pick and drop in the right archive by hand.

Mod metadata and cache-variant definitions live in
.github/configs/fomod-metadata.yaml, not here; the mod name and Nexus mod ID
(also needed by nexus-upload.yaml) live in .github/configs/project.yaml
instead, so both stay in sync. This script is just the logic that turns
that config into FOMOD XML via pyfomod.

Each cache variant's type (Recommended vs Optional) is gameDependency-conditioned
so the mod manager pre-selects the matching runtime automatically, same
mechanism powerof3's mods (e.g. po3-Tweaks) use across SE/AE/VR variants --
see pack-skse-mod's make-fomod.yml. gameDependency has no comparison
operator or negation, only "installed game version >= X"; each option's
pattern list checks every variant's threshold ordered highest-to-lowest so
the first (most specific) match wins, rather than a lower/looser threshold
also matching and overriding it. cache_variants in the config must stay
ordered highest game_version first for this to hold.

Usage:
    build-fomod-package.py --core DIR --output DIR --version VER
        [--se-cache DIR] [--vr-cache DIR] [--clang-dll DIR] [--config PATH]

DIR arguments are extracted trees (not archives); --output is a staging
directory this script creates fresh -- the caller 7z's it afterward.

A cache that is missing or fails `verify_shader_cache.py structure` is dropped
with a warning, never offered; if every cache is dropped the package is just the
AIO. --clang-dll is a tree holding SKSE/Plugins/CommunityShaders.dll from the
clang-cl build; it becomes an optional "experimental" install that overwrites the
Core DLL, and is dropped with a warning when the DLL is missing or implausible.
A staged tree missing a file that ModuleConfig.xml names is an error.
"""

import argparse
import configparser
import importlib.util
import shutil
import sys
import xml.etree.ElementTree as ET
from pathlib import Path

import pyfomod
import yaml

REPO_ROOT = Path(__file__).resolve().parent.parent.parent
CONFIGS_DIR = REPO_ROOT / ".github" / "configs"
DEFAULT_CONFIG = CONFIGS_DIR / "fomod-metadata.yaml"
DEFAULT_PROJECT_CONFIG = CONFIGS_DIR / "project.yaml"
PLUGIN_DLL = Path("SKSE/Plugins/CommunityShaders.dll")
MIN_DLL_BYTES = 1_000_000


def load_cache_verifier():
    spec = importlib.util.spec_from_file_location("verify_shader_cache", REPO_ROOT / "tools" / "verify_shader_cache.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def cache_problem(verifier, cache_dir):
    """Why a cache must not be offered, or None when it is structurally sound."""
    if cache_dir is None or not cache_dir.is_dir():
        return "not a directory"
    try:
        verifier.verify_structure(cache_dir)
    except (OSError, ValueError, KeyError, configparser.Error) as error:
        return str(error)
    return None


def clang_problem(clang_dir):
    """Why the clang-cl DLL must not be offered, or None when it looks like a real PE image."""
    if clang_dir is None:
        return "not provided"
    dll = clang_dir / PLUGIN_DLL
    if not dll.is_file():
        return f"{PLUGIN_DLL.as_posix()} is missing"
    if dll.stat().st_size < MIN_DLL_BYTES:
        return f"{PLUGIN_DLL.as_posix()} is under {MIN_DLL_BYTES} bytes"
    with dll.open("rb") as handle:
        if handle.read(2) != b"MZ":
            return f"{PLUGIN_DLL.as_posix()} is not a PE image"
    return None


def missing_staged_files(output):
    """Sources named by ModuleConfig.xml that are absent or empty in the staged tree."""
    config = ET.parse(output / "fomod" / "ModuleConfig.xml").getroot()
    missing = []
    for element in config.iter():
        source = element.get("source")
        if not source:
            continue
        path = output / source.replace("\\", "/")
        if path.is_dir():
            present = any(path.iterdir())
        else:
            present = path.is_file() and path.stat().st_size > 0
        if not present:
            missing.append(source)
    return missing


def parse_args():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--core", required=True, type=Path, help="Extracted AIO tree (required install files)")
    parser.add_argument("--output", required=True, type=Path, help="Staging directory to create")
    parser.add_argument("--version", required=True, help="Mod version for fomod/info.xml")
    parser.add_argument("--se-cache", type=Path, help="Extracted SE/AE ShaderCache/ tree")
    parser.add_argument("--vr-cache", type=Path, help="Extracted VR ShaderCache/ tree")
    parser.add_argument("--clang-dll", type=Path, help="Extracted tree holding the clang-cl SKSE/Plugins/CommunityShaders.dll")
    parser.add_argument("--config", type=Path, default=DEFAULT_CONFIG, help="fomod-metadata.yaml path")
    parser.add_argument("--project-config", type=Path, default=DEFAULT_PROJECT_CONFIG, help="project.yaml path")
    return parser.parse_args()


def build_clang_page(clang):
    """Two radio options, each installing its own plugin DLL, so no installer has to
    resolve two files with one destination (Vortex keeps the Core copy)."""
    page = pyfomod.Page()
    page.name = clang["page_name"]

    group = pyfomod.Group()
    group.name = clang["group_name"]
    group.type = pyfomod.GroupType.EXACTLYONE

    choices = (
        (clang["default_name"], clang["default_description"], clang["default_staging_subdir"], True),
        (clang["name"], clang["description"], clang["staging_subdir"], False),
    )
    for name, description, staging, default in choices:
        option = pyfomod.Option()
        option.name = name
        option.description = description
        option.files[f"{staging}/SKSE/"] = "SKSE"
        option.type = pyfomod.OptionType.RECOMMENDED if default else pyfomod.OptionType.OPTIONAL
        group.append(option)

    page.append(group)
    return page


def build_root(args, config, project, available_variants, clang_available=False):
    mod = config["mod"]
    root = pyfomod.Root()
    # moduleName renders as the wizard's header on every page -- append the
    # version here too, not just in info.xml's <Version> (metadata some mod
    # managers only show in a separate panel, easy to miss during install).
    root.name = f"{project['mod_display_name']} {args.version}"
    root.author = mod["author"]
    root.version = args.version
    root.description = mod["description"]
    root.website = f"https://www.nexusmods.com/skyrimspecialedition/mods/{project['nexus_mod_id']}"
    root.files["Core/"] = "."
    if mod.get("header_image"):
        root.image = f"fomod/images/{Path(mod['header_image']).name}"

    if clang_available:
        root.pages.append(build_clang_page(config["clang_option"]))

    if not available_variants:
        return root

    step = config["install_step"]
    page = pyfomod.Page()
    page.name = step["page_name"]

    group = pyfomod.Group()
    group.name = step["group_name"]
    group.type = pyfomod.GroupType.EXACTLYONE

    for variant in available_variants:
        option = pyfomod.Option()
        option.name = variant["name"]
        option.description = variant["description"]
        option.files[f"{variant['staging_subdir']}/ShaderCache/"] = step["cache_destination"]

        option_type = pyfomod.Type()
        option_type.default = pyfomod.OptionType.OPTIONAL
        # All configured variants, not just available_variants: if one variant's
        # cache wasn't staged this run, its higher/lower threshold must still be
        # present here to keep intercepting so a surviving option's own (now
        # unopposed) threshold doesn't over-match a runtime it doesn't own.
        for other in config["cache_variants"]:
            conditions = pyfomod.Conditions()
            conditions[None] = other["game_version"]
            is_self = other["name"] == variant["name"]
            option_type[conditions] = pyfomod.OptionType.RECOMMENDED if is_self else pyfomod.OptionType.OPTIONAL
        option.type = option_type

        group.append(option)

    skip = pyfomod.Option()
    skip.name = step["skip_name"]
    skip.description = step["skip_description"]
    skip.flags["skipShaderCache"] = "true"
    # Without a recommendation MO2 selects the first cache, even if it doesn't match.
    skip_type = pyfomod.Type()
    skip_type.default = pyfomod.OptionType.RECOMMENDED
    for variant in config["cache_variants"]:
        conditions = pyfomod.Conditions()
        conditions[None] = variant["game_version"]
        skip_type[conditions] = pyfomod.OptionType.OPTIONAL if variant in available_variants else pyfomod.OptionType.RECOMMENDED
    skip.type = skip_type
    group.append(skip)

    page.append(group)
    root.pages.append(page)
    return root


def main():
    args = parse_args()

    if not args.core.is_dir():
        print(f"error: --core {args.core} is not a directory", file=sys.stderr)
        return 1
    if not (args.core / PLUGIN_DLL).is_file():
        print(f"error: --core {args.core} has no {PLUGIN_DLL.as_posix()}", file=sys.stderr)
        return 1

    config = yaml.safe_load(args.config.read_text(encoding="utf-8"))
    project = yaml.safe_load(args.project_config.read_text(encoding="utf-8"))

    if args.output.exists():
        shutil.rmtree(args.output)
    args.output.mkdir(parents=True)

    shutil.copytree(args.core, args.output / "Core")

    clang_available = False
    if args.clang_dll is not None:
        problem = clang_problem(args.clang_dll)
        if problem:
            print(f"::warning::Dropping the clang-cl DLL option: {problem}", file=sys.stderr)
        else:
            clang = config["clang_option"]
            clang_target = args.output / clang["staging_subdir"] / PLUGIN_DLL
            clang_target.parent.mkdir(parents=True)
            shutil.copy2(args.clang_dll / PLUGIN_DLL, clang_target)
            clang_pdb = args.clang_dll / PLUGIN_DLL.with_suffix(".pdb")
            if clang_pdb.is_file():
                shutil.copy2(clang_pdb, clang_target.with_suffix(".pdb"))
            # The default DLL (and its PDB) leave Core so each choice installs exactly one.
            default_dir = args.output / clang["default_staging_subdir"] / PLUGIN_DLL.parent
            default_dir.mkdir(parents=True)
            for name in (PLUGIN_DLL.name, PLUGIN_DLL.with_suffix(".pdb").name):
                moved = args.output / "Core" / PLUGIN_DLL.parent / name
                if moved.is_file():
                    shutil.move(str(moved), default_dir / name)
            clang_available = True

    verifier = load_cache_verifier()
    available_variants = []
    for variant in config["cache_variants"]:
        cache_dir = getattr(args, variant["cli_arg"])
        if cache_dir is None:
            continue
        problem = cache_problem(verifier, cache_dir)
        if problem:
            print(f"::warning::Dropping the {variant['name']} shader cache option: {problem}", file=sys.stderr)
            continue
        shutil.copytree(cache_dir, args.output / variant["staging_subdir"] / "ShaderCache")
        available_variants.append(variant)

    root = build_root(args, config, project, available_variants, clang_available)
    errors = root.validate()
    if errors:
        print("error: generated ModuleConfig.xml failed validation:", file=sys.stderr)
        for error in errors:
            print(f"  {error}", file=sys.stderr)
        return 1

    fomod_dir = args.output / "fomod"
    fomod_dir.mkdir(parents=True, exist_ok=True)
    pyfomod.write(root, (fomod_dir / "info.xml", fomod_dir / "ModuleConfig.xml"))

    header_image = config["mod"].get("header_image")
    if header_image:
        src = REPO_ROOT / header_image
        if not src.is_file():
            print(f"error: mod.header_image {src} does not exist", file=sys.stderr)
            return 1
        images_dir = args.output / "fomod" / "images"
        images_dir.mkdir(parents=True, exist_ok=True)
        shutil.copy2(src, images_dir / src.name)

    missing = missing_staged_files(args.output)
    if missing:
        print(f"error: ModuleConfig.xml references files that are missing or empty: {', '.join(missing)}", file=sys.stderr)
        return 1

    print(f"Staged FOMOD package at {args.output} ({len(available_variants)} shader-cache option(s), clang-cl option: {'yes' if clang_available else 'no'})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
