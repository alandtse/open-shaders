#!/usr/bin/env python3
"""Compile every shader the plugin builds at runtime through Util::CompileShader or the standalone queue.

A runtime compile failure only disables its feature and logs an error, so this runs the same compiles offline:
each shader flat and VR, with and without REVERSE_Z, the defines Util::CompileShader adds at runtime.
Variants whose defines C++ builds dynamically come from .github/configs/runtime-shader-variants.json.
A shader that C++ names but no job compiles (a path built from a constant, a lazy wrapper) is reported
as UNSWEPT and fails the run until its entries are added there.

Usage:
  python tools/validate-runtime-shaders.py [--shader-dir build/ALL/aio/Shaders | --from-source] [--fxc PATH] [--jobs N]
"""

import argparse
import importlib.util
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
VARIANTS_FILE = ROOT / ".github/configs/runtime-shader-variants.json"

STAGE_DEFINES = {"ps": "PSHADER", "vs": "VSHADER", "gs": "GEOMETRYSHADER", "hs": "HULLSHADER", "ds": "DOMAINSHADER", "cs": "COMPUTESHADER"}
GLOBAL_VARIANTS = {"base": [], "reverse-z": ["REVERSE_Z"], "vr": ["VR"], "vr+reverse-z": ["VR", "REVERSE_Z"]}
SUFFIX_PROFILES = [
    (".cs.hlsl", "cs_5_0"), ("CS.hlsl", "cs_5_0"),
    (".ps.hlsl", "ps_5_0"), ("PS.hlsl", "ps_5_0"),
    (".vs.hlsl", "vs_5_0"), ("VS.hlsl", "vs_5_0"),
    ("HS.hlsl", "hs_5_0"), ("DS.hlsl", "ds_5_0"),
]

CALL_ARGUMENTS = (
    r'\(\s*L"Data(?:\\\\|/)Shaders(?:\\\\|/)([^"]+)"\s*,\s*(\{[^;]*?\}\s*\}|\{\s*\}|[A-Za-z_][\w.:()]*)\s*,\s*"(\w+)"'
    r'(?:\s*,\s*"(\w+)"|(?=\s*\)))'
)
CALL_RE = re.compile("CompileShader" + CALL_ARGUMENTS)
LAZY_RE = re.compile(r"\.Get" + CALL_ARGUMENTS)  # Util::LazyShader::Get
# Util::AsyncShaderSet::Add<ID3D11XxxShader>(target, path, defines, "Entry"); path is a literal or a named constant.
SET_CALL_RE = re.compile(r"(?:\.|->)Add<\w+>\(")
SET_ADD_RE = re.compile(
    r'(?:\.|->)Add<ID3D11(\w+)Shader>\([^,;"]+,\s*(L"[^"]+"|\w+)'
    r'(?:\s*,\s*(\{[^;]*?\}\s*\}|\{\s*\}|\w+\(\{[^;]*?\}\)|(?:std::move\()?\w+\)?)(?:\s*,\s*"(\w+)"(?:\s*,\s*&\w+)?)?)?\s*\)'
)
SET_PATH_RE = re.compile(r'L"Data(?:\\\\|/)Shaders(?:\\\\|/)([^"]+\.hlsl)"')
PATH_CONSTANT_RE = re.compile(r'constexpr\s+auto\s+(\w+)\s*=\s*(L"[^"]+")')
SET_PROFILES = {"Vertex": "vs_5_0", "Pixel": "ps_5_0", "Compute": "cs_5_0", "Geometry": "gs_5_0", "Hull": "hs_5_0", "Domain": "ds_5_0"}
PAIR_RE = re.compile(r'\{\s*(?:"(\w+)"|[^{},]*\?\s*"(\w+)"\s*:\s*"(\w+)")\s*,\s*(?:nullptr|"([^"]*)")\s*\}')
# PostProcessFeature::Compile{Compute,Raster}ShadersAsync descriptor lists (std::vector or std::array): each
# `{ &program, "file.hlsl", { defines }, "Entry" }` entry is one job, its stage taken from the list's element
# type or the entry's own `XShaderCompileInfo{...}` type, and its directory from the queue call.
QUEUE_LIST_RE = re.compile(
    r"std::(?:vector<(Compute|Vertex|Pixel)ShaderCompileInfo>|array(?:<[^>]*>)?)\s+(\w+)\s*=?\s*\{(.*?)\}\s*;", re.S
)
QUEUE_ENTRY_RE = re.compile(
    r'(?:(Compute|Vertex|Pixel)ShaderCompileInfo\s*)?'
    r'\{\s*&[^,{}]+,\s*"([^"]+\.hlsl)"\s*(?:,\s*(\{(?:\s*\{[^{}]*\}(?:\s*,)?)*\s*\}))?\s*(?:,\s*"(\w+)")?\s*\}'
)
QUEUE_CALL_RE = re.compile(r'Compile(Compute|Raster)ShadersAsync\(\s*L"Data\\\\Shaders\\\\([^"]+)"\s*,([^;]*)\);')
QUEUE_PROFILES = {"Compute": "cs_5_0", "Vertex": "vs_5_0", "Pixel": "ps_5_0"}
CS_ENTRY_RE = re.compile(r'\[numthreads[^\]]*\]\s*(?:\[[^\]]*\]\s*)*void\s+(\w+)\s*\(')
PS_ENTRY_RE = re.compile(r'^\s*[\w:]+\s+(\w+)\s*\([^)]*\)\s*:\s*SV_TARGET', re.I | re.M)


def find_fxc(explicit):
    if explicit:
        return explicit
    found = shutil.which("fxc") or shutil.which("fxc.exe")
    if found:
        return found
    sdk = Path(r"C:\Program Files (x86)\Windows Kits\10\bin")
    for version in sorted(sdk.glob("10.*"), reverse=True):
        candidate = version / "x64" / "fxc.exe"
        if candidate.exists():
            return str(candidate)
    sys.exit("fxc.exe not found: pass --fxc")


def parse_literal_defines(text):
    """Returns one define list per ternary branch found in a literal initializer."""
    sets = [[]]
    for name, left, right, value in PAIR_RE.findall(text):
        if name:
            for s in sets:
                s.append(f"{name}={value}" if value else name)
        else:
            sets = [s + [left] for s in sets] + [s + [right] for s in sets]
    return sets


def collect_queued(text, calls):
    """Adds the jobs of every PostProcessFeature queue call whose descriptor lists have literal initializers.

    Lists filled at runtime (push_back loops) have no initializer; build_jobs still suffix-scans queued
    files so their entries are compiled too.
    """
    lists = {name: (kind, body) for kind, name, body in QUEUE_LIST_RE.findall(text)}
    for _, directory, args in QUEUE_CALL_RE.findall(text):
        directory = directory.replace("\\\\", "/")
        for arg in (a.strip() for a in args.split(",")):
            if arg not in lists:
                continue
            list_kind, body = lists[arg]
            for entry_kind, filename, defines, entry in QUEUE_ENTRY_RE.findall(body):
                kind = entry_kind or list_kind
                if not kind:
                    continue
                literal = parse_literal_defines(defines) if defines else [[]]
                for d in literal:
                    calls.setdefault((f"{directory}/{filename}", QUEUE_PROFILES[kind], entry or "main"), set()).add(tuple(d))


def suffix_profile(shader):
    """Returns the profile a shader's file name implies, or None."""
    return next((profile for suffix, profile in SUFFIX_PROFILES if shader.endswith(suffix)), None)


def source_texts(source_root=ROOT, only=None):
    """Yields the text of every C++ source and header under src/, or of the repo-relative paths in `only`."""
    for path in (source_root / "src").rglob("*"):
        # LazyShader.h forwards its callers' arguments, which LAZY_RE reads at each Get.
        if path.suffix in (".cpp", ".h", ".inl") and path.name != "LazyShader.h" and (only is None or path.relative_to(source_root).as_posix() in only):
            yield path.read_text(encoding="utf-8", errors="ignore")


def parse_calls(pattern, text):
    """Yields ((shader, profile, entry), defines text) for every blocking compile the pattern matches."""
    for shader, defines, profile, entry in pattern.findall(text):
        yield (shader.replace("\\\\", "/"), profile, entry or "main"), defines


def parse_set_calls(text):
    """Yields ((shader, profile, entry), defines text) for every Util::AsyncShaderSet::Add call."""
    constants = dict(PATH_CONSTANT_RE.findall(text))
    for start in SET_CALL_RE.finditer(text):
        call = SET_ADD_RE.match(text, start.start())
        path = call and SET_PATH_RE.fullmatch(constants.get(call[2], call[2]))
        if not path:
            line = text[start.start():].split("\n", 1)[0]
            raise ValueError(f"{line}: queue shaders with a literal or constexpr path and a literal entry point, so the release cache includes them")
        yield (path[1].replace("\\\\", "/"), SET_PROFILES[call[1]], call[4] or "main"), call[3] or "{}"


def is_literal(defines):
    """True when parse_literal_defines reads every pair of the list."""
    return defines.startswith("{") and len(re.findall(r"\{[^{}]*\}", defines[1:-1])) == len(PAIR_RE.findall(defines))


def collect_calls(source_root=ROOT):
    """Returns (direct, queued): Util::CompileShader, LazyShader and AsyncShaderSet jobs, and PostProcessFeature queue jobs."""
    calls, queued = {}, {}
    for text in source_texts(source_root):
        for key, defines in (*parse_calls(CALL_RE, text), *parse_calls(LAZY_RE, text), *parse_set_calls(text)):
            literal = parse_literal_defines(defines) if defines.startswith("{") else [[]]
            for d in literal:
                calls.setdefault(key, set()).add(tuple(d))
        collect_queued(text, queued)
    return calls, queued


def runtime_define_jobs(source_root=ROOT):
    """Returns the (shader, profile, entry) jobs that are passed a define list C++ builds at runtime.

    The parser cannot read such a list, so the release cache misses the shader unless its defines are declared.
    """
    return {key for text in source_texts(source_root)
            for key, defines in (*parse_calls(CALL_RE, text), *parse_calls(LAZY_RE, text), *parse_set_calls(text))
            if not is_literal(defines)}


def discover_entries(source, profile):
    if re.search(r"\bmain\s*\(", source):
        return ["main"]
    if profile.startswith("cs"):
        return CS_ENTRY_RE.findall(source) or ["main"]
    if profile.startswith("ps"):
        return PS_ENTRY_RE.findall(source) or ["main"]
    return ["main"]


def collect_jobs(shader_files, config, source_root):
    variants, skip = config.get("variants", {}), config.get("skip", {})
    jobs = {}
    direct, queued = collect_calls(source_root)
    for found in (direct, queued):
        for key, define_sets in found.items():
            jobs.setdefault(key, set()).update(define_sets)
    # A direct call names every entry the file is compiled with. A queued file can also be compiled from
    # runtime-filled lists the parser cannot read, so it is still suffix-scanned for further entries.
    covered = {shader.lower() for shader, _, _ in direct}
    scanned = set()
    for rel, path in shader_files:
        if "/" not in rel or rel.lower() in covered:
            continue
        profile = suffix_profile(rel)
        if not profile:
            continue
        for entry in discover_entries(path.read_text(encoding="utf-8", errors="ignore"), profile):
            jobs.setdefault((rel, profile, entry), set()).add(())
            scanned.add((rel, profile, entry))

    for shader, overrides in variants.items():
        # An override without "profile" takes the stage the shader was discovered with, else its suffix's stage.
        default_profile = next((p for (s, p, _) in jobs if s == shader), None)
        if not default_profile:
            default_profile = suffix_profile(shader) or "cs_5_0"
        keyed = [((o.get("profile", default_profile), o.get("entry", "main")), tuple(o["defines"])) for o in overrides]
        listed = {k for k, _ in keyed}
        for key in [k for k in scanned if k[0] == shader and k[2] == "main" and k[1:] not in listed]:
            jobs.pop(key, None)  # the scan's fallback guess, for a file whose entries the variants name
        for key in {k for k, _ in keyed}:
            jobs[(shader, *key)] = {d for k, d in keyed if k == key}

    return {k: v for k, v in jobs.items() if k[0] not in skip}, skip


def build_jobs(shader_dir, config):
    files = ((path.relative_to(shader_dir).as_posix(), path) for path in shader_dir.rglob("*.hlsl"))
    return collect_jobs(files, config, ROOT)


def names_shader(sources, rel):
    """Whether C++ text names the shader's file.

    No identifier character may touch the name, so aces.hlsl is not matched inside a mention of ColorSpaces.hlsli.
    """
    return re.search(rf"(?<!\w){re.escape(rel.rpartition('/')[2])}(?!\w)", sources) is not None


def find_unswept(shader_dir, jobs, skip):
    """Returns shaders that C++ names but no job compiles, such as ones compiled through a path constant."""
    sources = "\n".join(source_texts())
    swept = {shader.lower() for shader, _, _ in jobs} | {shader.lower() for shader in skip}
    found = (path.relative_to(shader_dir).as_posix() for path in shader_dir.rglob("*.hlsl"))
    return sorted(r for r in found if "/" in r and r.lower() not in swept and names_shader(sources, r))


def load_builder():
    spec = importlib.util.spec_from_file_location("build_shader_cache", ROOT / "tools/build-shader-cache.py")
    builder = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(builder)
    return builder


def select_affected(builder, jobs, shader_dir, changed_list, source_root=ROOT):
    """Keeps the jobs whose shader, an include of it, or the C++ file naming it changed.

    Returns every job when the shader change set cannot be narrowed."""
    affected, changed = builder.affected_shader_sources(shader_dir, changed_list, "Runtime shader selection")
    if affected is None:
        return jobs
    from hlslkit.include_graph import normalize_rel

    sources = "\n".join(source_texts(source_root, only={path.replace("\\", "/") for path in changed}))
    return {key: sets for key, sets in jobs.items()
            if normalize_rel(key[0]) in affected or names_shader(sources, key[0])}


def compile_command(fxc, shader_dir, job):
    (shader, profile, entry), defines, variant = job
    args = [fxc, "-nologo", "-T", profile, "-E", entry, "-I", str(shader_dir), "-Fo", os.devnull]
    for d in [STAGE_DEFINES[profile[:2]], *defines, *GLOBAL_VARIANTS[variant]]:
        args.append("-D" + d)
    return args + [str(shader_dir / shader)]


def compile_one(shader_dir, job, command):
    shader = job[0][0]
    if not (shader_dir / shader).exists():
        return job, False, f"missing source {shader}"
    result = subprocess.run(command, capture_output=True, text=True)
    errors = [line for line in (result.stdout + result.stderr).splitlines() if "error" in line.lower()]
    return job, result.returncode == 0, "\n".join(errors[:5])


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--shader-dir", type=Path, default=ROOT / "build/ALL/aio/Shaders")
    parser.add_argument("--from-source", action="store_true", help="assemble package/ and features/ shaders into a temp dir")
    parser.add_argument("--fxc")
    parser.add_argument("--jobs", type=int, default=os.cpu_count())
    parser.add_argument("--changed-list-file", type=Path,
                        help="changed repo-relative paths, one per line; compile only what they affect (empty: everything)")
    args = parser.parse_args()

    fxc = find_fxc(args.fxc)
    config = json.loads(VARIANTS_FILE.read_text(encoding="utf-8"))
    builder = load_builder()
    with tempfile.TemporaryDirectory() as temp:
        shader_dir = args.shader_dir
        if args.from_source:
            shader_dir = Path(temp) / "Shaders"
            builder.stage_merged_shaders(shader_dir)
        elif not shader_dir.is_dir():
            sys.exit(f"{shader_dir} does not exist: run the prepare_shaders target or pass --from-source")

        jobs, skip = build_jobs(shader_dir, config)
        unswept = find_unswept(shader_dir, jobs, skip)
        if args.changed_list_file:
            jobs = select_affected(builder, jobs, shader_dir, args.changed_list_file)
        tasks = [(key, d, v) for key, sets in sorted(jobs.items()) for d in sorted(sets) for v in GLOBAL_VARIANTS
                 if not ("VR" in GLOBAL_VARIANTS[v] and ("VR" in d or "NATIVE_LLF=1" in d))]
        commands = [compile_command(fxc, shader_dir, task) for task in tasks]
        groups = builder.group_identical_compiles(commands, args.jobs)
        with ThreadPoolExecutor(args.jobs) as pool:
            compiled = pool.map(lambda group: compile_one(shader_dir, tasks[group[0]], commands[group[0]]), groups)
            results = [(tasks[index], ok, err) for group, (_, ok, err) in zip(groups, compiled) for index in group]

    failures = [(job, err) for job, ok, err in results if not ok]
    for ((shader, profile, entry), defines, variant), err in failures:
        print(f"FAIL {shader} [{profile} {entry}] defines={list(defines)} globals={variant}\n  {err}")
    for shader, reason in skip.items():
        print(f"SKIP {shader}: {reason}")
    for shader in unswept:
        print(f"UNSWEPT {shader}: add its entries to {VARIANTS_FILE.name}")
    print(f"{len(results)} variants ({len(groups)} distinct) across {len(jobs)} shader entries, {len(failures)} failed")
    return 1 if failures or unswept else 0


if __name__ == "__main__":
    sys.exit(main())
