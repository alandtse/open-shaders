#!/usr/bin/env python3
"""Check a release cache offline, then prove reuse during a fresh game session."""

import argparse
import configparser
import hashlib
import importlib.util
import json
import re
import struct
import sys
import tempfile
import time
import urllib.request
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SPEC = importlib.util.spec_from_file_location("build_shader_cache", ROOT / "tools/build-shader-cache.py")
builder = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(builder)
BLOB_STAGES = {".pso": 0, ".vso": 1, ".gso": 2, ".cso": 5}
PACK_PATH = Path("SKSE/Plugins/CommunityShaders/PrecompiledShaderCache")


def require(condition, message):
    if not condition:
        raise ValueError(message)


def compare(label, expected, actual):
    differences = sorted(key for key in expected.keys() | actual.keys()
                         if expected.get(key) != actual.get(key))
    require(not differences, f"{label}: {len(differences)} mismatches: {', '.join(differences[:12])}")


def read_info(path):
    ini = configparser.ConfigParser()
    with path.open(encoding="utf-8-sig") as stream:
        ini.read_file(stream)
    return {section: dict(ini[section]) for section in ini.sections()}


def read_manifest(cache):
    manifest = json.loads((cache / "Manifest.json").read_text(encoding="utf-8-sig"))
    require(isinstance(manifest, dict), "Cache manifest must be an object")
    require(manifest.get("schemaVersion") == 1, "Unknown cache manifest schema")
    entries = manifest.get("entries")
    require(isinstance(entries, dict) and entries, "Cache manifest is empty or invalid")
    require(all(isinstance(value, str) and re.fullmatch(r"[0-9a-f]{32}", value)
                for value in entries.values()), "Invalid manifest digest")
    hashes = manifest.get("bytecodeHashes")
    require(isinstance(hashes, dict) and hashes.keys() == entries.keys(), "Incomplete bytecode hash coverage")
    require(all(isinstance(value, str) and re.fullmatch(r"[0-9a-f]{32}", value)
                for value in hashes.values()), "Invalid bytecode hash")
    return entries, hashes


def blob_paths(cache):
    paths = {path.relative_to(cache).as_posix(): path for path in cache.rglob("*")
             if path.is_file() and path.suffix in BLOB_STAGES}
    require(paths, f"No shader blobs in {cache}")
    return paths


def check_dxbc(path, profile=None):
    data = path.read_bytes()
    require(len(data) >= 32 and data[:4] == b"DXBC", f"Invalid DXBC: {path}")
    version, size, count = struct.unpack_from("<III", data, 20)
    require(version == 1 and size == len(data) and 0 < count <= (size - 32) // 4,
            f"Invalid DXBC header: {path}")
    shader_found = False
    for offset in struct.unpack_from(f"<{count}I", data, 32):
        require(32 + count * 4 <= offset <= size - 8, f"Invalid DXBC chunk: {path}")
        length = struct.unpack_from("<I", data, offset + 4)[0]
        require(offset + 8 + length <= size, f"Truncated DXBC chunk: {path}")
        if data[offset:offset + 4] in (b"SHEX", b"SHDR"):
            require(length >= 8, f"Empty shader program: {path}")
            token = struct.unpack_from("<I", data, offset + 8)[0]
            stage = token >> 16
            if profile:
                expected = {"ps": 0, "vs": 1, "gs": 2, "hs": 3, "ds": 4, "cs": 5}[profile.split("_")[0]]
                valid_stage = stage == expected
            elif path.suffix == ".cso" and re.search(r"\.hlsl\.\w+\.[0-9a-f]{32}\.cso$", path.name, re.I):
                # Standalone hull, domain and compute shaders share the .cso extension.
                valid_stage = stage in (3, 4, 5)
            else:
                valid_stage = stage == BLOB_STAGES[path.suffix]
            require(valid_stage, f"Wrong shader stage: {path}")
            shader_found = True
    require(shader_found, f"Missing shader program: {path}")


def verify_structure(cache):
    """Check a cache on its own, without the source tree: a readable Info.ini, a valid manifest matching the blobs one to one, and intact DXBC in every blob."""
    require((cache / "Info.ini").is_file(), f"Missing Info.ini in {cache}")
    read_info(cache / "Info.ini")
    blobs = blob_paths(cache)
    entries, _ = read_manifest(cache)
    compare("Manifest coverage", dict.fromkeys(blobs, True), dict.fromkeys(entries, True))
    for path in blobs.values():
        check_dxbc(path)
    return {"entries": len(entries)}


def verify_artifact(cache, shaders, source_root, runtime, plugin_version=None):
    """Validate every captured permutation against the current default AIO profile."""
    from hlslkit.shader_digest import combine_hashes, compute_shader_content_digest, hash_bytes, hash_string, to_hex

    require(sys.platform == "win32", "Artifact validation requires Windows include ordering")
    strip, include, disabled = builder.profile_strip_defines(source_root, "aio", runtime)
    config = source_root / ".github/configs" / (
        "shader-validation-vr.yaml" if runtime == "VR" else "shader-validation.yaml")
    with tempfile.TemporaryDirectory() as directory:
        temporary = Path(directory)
        profile = builder.filter_profile_defines(config, temporary / "profile.yaml", strip, source_root)
        permutations = builder.release_shader_permutations(profile, runtime, source_root)
        required_features = include - builder.RUNTIME_EXCLUDED_FEATURES[runtime]
        present_features = {path.stem for path in (shaders / "Features").glob("*.ini")}
        require(not required_features - present_features,
                f"Missing packaged feature INIs: {sorted(required_features - present_features)}")
        builder.write_info_ini(temporary, shaders,
                               plugin_version or builder.default_plugin_version(source_root),
                               runtime, include, disabled)
        compare("Feature profile / Info.ini", read_info(temporary / "Info.ini"), read_info(cache / "Info.ini"))

    blobs = blob_paths(cache)
    compare("Captured permutation coverage", dict.fromkeys(permutations, True), dict.fromkeys(blobs, True))
    entries, hashes = read_manifest(cache)
    compare("Manifest coverage", dict.fromkeys(blobs, True), dict.fromkeys(entries, True))
    runtime_tag = "VR;" if runtime == "VR" else ""
    # Effect and Lighting pixel shaders compile with fxc /Od and fold that policy into their digest;
    # every other permutation keeps the optimization tag empty so the shipped cache stays valid.
    global_digests = {skips: hash_string(runtime_tag + (builder.SKIPPED_OPTIMIZATION_TAG if skips else ""))
                      for skips in (False, True)}
    source_digests = {}
    expected = {}
    for relative, (source, key) in permutations.items():
        skips = builder.skips_optimization(relative)
        if (source, skips) not in source_digests:
            digest = compute_shader_content_digest(shaders / source, shaders)
            require(digest is not None, f"Cannot hash packaged shader {source}")
            source_digests[(source, skips)] = combine_hashes(digest, global_digests[skips])
        if key.startswith("standalone:"):
            digest = compute_shader_content_digest(shaders / source, shaders)
            expected[relative] = to_hex(combine_hashes(digest, int(key.split(":", 1)[1], 16)))
        else:
            expected[relative] = to_hex(combine_hashes(source_digests[(source, skips)], hash_string(key)))
    compare("Runtime content / permutation digests", expected, entries)
    compare("Recorded bytecode hashes", hashes, {name: to_hex(hash_bytes(path.read_bytes())) for name, path in blobs.items()})
    requests = builder.extra_shader_requests(source_root, runtime)
    for name, path in blobs.items():
        check_dxbc(path, requests.get(name, {}).get("profile"))
    return {"runtime": runtime, "entries": len(entries), "defaultDisabledFeatures": sorted(disabled & include)}


def file_hash(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def cache_snapshot(cache):
    blobs = blob_paths(cache)
    entries, _ = read_manifest(cache)
    compare("Manifest coverage", dict.fromkeys(blobs, True), dict.fromkeys(entries, True))
    return {"entries": entries, "info": read_info(cache / "Info.ini"),
            "files": {path.relative_to(cache).as_posix(): {"sha256": file_hash(path), "mtime_ns": path.stat().st_mtime_ns}
                      for path in cache.rglob("*") if path.is_file()}}


def installation_hashes(data):
    dll = data / "SKSE/Plugins/CommunityShaders.dll"
    require(dll.is_file(), f"Missing plugin: {dll}")
    paths = [dll] + [path for path in (data / "Shaders").rglob("*") if path.is_file()]
    require(len(paths) > 1, "Installed shader tree is missing")
    return {path.relative_to(data).as_posix(): file_hash(path) for path in paths}


def require_empty_writable_cache(cache):
    require(not any(p.is_file() and (p.suffix in BLOB_STAGES or "ContentStore" in p.parts)
                    for p in cache.rglob("*")), f"Writable shader cache contains compiled shaders: {cache}")


def take_snapshot(data, reference, log, runtime, writable_cache=None):
    """Require the installed cache to match the fresh build before the game starts."""
    require(reference.resolve() != (data / PACK_PATH).resolve(),
            "Reference cache must be a separate fresh build artifact")
    writable_cache = writable_cache or data / "ShaderCache"
    require_empty_writable_cache(writable_cache)
    installed = cache_snapshot(data / PACK_PATH)
    shipped = cache_snapshot(reference)
    for label in ("entries", "info"):
        compare(f"Installed vs shipped {label}", shipped[label], installed[label])
    compare("Installed vs shipped files",
            {k: v["sha256"] for k, v in shipped["files"].items()},
            {k: v["sha256"] for k, v in installed["files"].items()})
    old_log = log.read_text(encoding="utf-8-sig", errors="replace") if log.exists() else ""
    return {"schemaVersion": 2, "runtime": runtime, "data": str(data.resolve()), "log": str(log.resolve()),
            "writableCache": str(writable_cache.resolve()),
            "previousLogStart": old_log.splitlines()[0] if old_log else "",
            "installation": installation_hashes(data), "cache": installed, "created_ns": time.time_ns()}


def verify_log(text, snapshot, modified_ns):
    require(modified_ns > snapshot["created_ns"], "The game log predates the snapshot")
    lines = text.splitlines()
    require(lines and lines[0] != snapshot["previousLogStart"], "No fresh game session after the snapshot")
    version = snapshot["cache"]["info"]["Cache"]["pluginversion"]
    logged_version = re.search(r"\b(?:Loaded CommunityShaders |CommunityShaders v)(\S+)", lines[0])
    require(logged_version and logged_version.group(1) == version,
            "Game log does not match the installed plugin version")
    failures = re.findall(
        r"^.*(?:Shader compilation (?:started|completed)|Disk cache mismatch|Disk cache HELD|"
        r"Partial disk cache invalidation|Disk-cached.*outdated|Compiling Task failed|"
        r"Unhandled .*compiling shader).*$", text, re.MULTILINE)
    require(not failures, "Runtime compiled or invalidated cache entries:\n" + "\n".join(failures[:12]))
    require("Using disk cache" in text, "Runtime did not accept the shipped feature profile")


def check_runtime_status(status):
    require(status.get("compiling") is False, "Shaders are still compiling")
    for key in ("failedTasks", "currentFailedCount", "digestMissTasks", "totalTasks", "completedTasks",
                "diskHitTasks", "digestHitTasks", "precompiledHitTasks"):
        require(type(status.get(key)) is int and status[key] >= 0, f"Invalid live counter: {key}")
    for key in ("failedTasks", "currentFailedCount", "digestMissTasks"):
        require(status.get(key) == 0, f"{key} must be zero, got {status.get(key)}")
    total = status.get("totalTasks", 0)
    require(total > 0 and status.get("completedTasks") == total, "No completed shader workload")
    require(status.get("diskHitTasks") == total, "Some shader tasks were not disk-cache hits")
    require(status.get("digestHitTasks", 0) > 0, "No content-digest cache hits")
    require(status["precompiledHitTasks"] > 0, "No verified reads from the installed pack")
    require(status.get("cacheMismatches") == [], "Live feature profile differs from the cache")
    for key in ("diskCacheHeld", "featureSetChanged", "featureSetRevertPending"):
        require(status.get(key) is False, f"Unexpected live cache state: {key}")


def live_status(endpoint, runtime):
    """Probe the requested live host before reading its Open Shaders counters."""
    def call(tool, kind):
        request = urllib.request.Request(endpoint.rstrip("/") + "/api/tool/" + tool,
                                         data=json.dumps({"kind": kind}).encode(),
                                         headers={"Content-Type": "application/json"})
        with urllib.request.urlopen(request, timeout=10) as response:
            value = json.load(response)
        require(isinstance(value, dict) and not value.get("error"), f"devbench {tool}: {value}")
        return value

    host = call("inspect", "state")
    require(host.get("vr") is (runtime == "VR"), "Wrong live Skyrim runtime")
    require(host.get("playerLoaded") is True, "Load the test save before verifying")
    before = call("inspect", "openshaders")
    require(before.get("plugin") == "CommunityShaders", "Open Shaders is not available on this host")
    time.sleep(0.3)
    after = call("inspect", "openshaders")
    require(after.get("plugin") == "CommunityShaders" and after.get("vr") is (runtime == "VR") and
            after.get("frame_count", 0) > before.get("frame_count", 0), "Live frames are not advancing")
    status = call("inspect", "shadercache")
    check_runtime_status(status)
    return status


def verify_session(snapshot, endpoint):
    require(snapshot.get("schemaVersion") == 2, "Take a fresh read-only cache snapshot")
    data, log = Path(snapshot["data"]), Path(snapshot["log"])
    initial_log = log.read_text(encoding="utf-8-sig", errors="replace")
    verify_log(initial_log, snapshot, log.stat().st_mtime_ns)
    status = live_status(endpoint, snapshot["runtime"])
    compare("Installed plugin / shaders changed during test", snapshot["installation"], installation_hashes(data))
    current = cache_snapshot(data / PACK_PATH)
    require_empty_writable_cache(Path(snapshot["writableCache"]))
    for label in ("entries", "info", "files"):
        compare(f"Cache {label} changed during game session", snapshot["cache"][label], current[label])
    final_status = live_status(endpoint, snapshot["runtime"])
    counters = ("totalTasks", "completedTasks", "diskHitTasks", "digestHitTasks", "digestMissTasks", "precompiledHitTasks")
    compare("Shader workload changed during inspection; rerun once it is idle",
            {key: status[key] for key in counters}, {key: final_status[key] for key in counters})
    final_log = log.read_text(encoding="utf-8-sig", errors="replace")
    verify_log(final_log, snapshot, log.stat().st_mtime_ns)
    require(final_log.splitlines()[0] == initial_log.splitlines()[0], "Game session changed during inspection")
    return {"runtime": snapshot["runtime"], "unchangedEntries": len(current["entries"]),
            "diskHitTasks": status["diskHitTasks"], "digestMissTasks": status["digestMissTasks"]}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    artifact = commands.add_parser("artifact", help="Validate an extracted default AIO cache on Windows")
    artifact.add_argument("--cache", type=Path, required=True)
    artifact.add_argument("--shaders", type=Path, required=True)
    artifact.add_argument("--source-root", type=Path, default=ROOT)
    artifact.add_argument("--runtime", choices=["SE", "VR"], required=True)
    artifact.add_argument("--plugin-version")
    structure = commands.add_parser("structure", help="Validate an extracted cache's own consistency (no source tree needed)")
    structure.add_argument("--cache", type=Path, required=True)
    snapshot = commands.add_parser("snapshot", help="Before launch: snapshot a fresh installed build")
    snapshot.add_argument("--data", type=Path, required=True)
    snapshot.add_argument("--reference-cache", type=Path, required=True)
    snapshot.add_argument("--writable-cache", type=Path, help="Effective writable ShaderCache directory, e.g. in MO2 Overwrite")
    snapshot.add_argument("--log", type=Path, required=True)
    snapshot.add_argument("--runtime", choices=["SE", "VR"], required=True)
    snapshot.add_argument("--out", type=Path, required=True)
    verify = commands.add_parser("session", help="After loading the test save: verify live cache reuse")
    verify.add_argument("--snapshot", type=Path, required=True)
    verify.add_argument("--endpoint", required=True, help="Live devbench base URL, e.g. http://127.0.0.1:8920")
    args = parser.parse_args()
    try:
        if args.command == "artifact":
            result = verify_artifact(args.cache, args.shaders, args.source_root, args.runtime, args.plugin_version)
        elif args.command == "structure":
            result = verify_structure(args.cache)
        elif args.command == "snapshot":
            result = take_snapshot(args.data, args.reference_cache, args.log, args.runtime, args.writable_cache)
            args.out.parent.mkdir(parents=True, exist_ok=True)
            args.out.write_text(json.dumps(result, indent=2), encoding="utf-8")
            result = {"snapshot": str(args.out), "entries": len(result["cache"]["entries"])}
        else:
            result = verify_session(json.loads(args.snapshot.read_text(encoding="utf-8")), args.endpoint)
    except (OSError, ValueError, KeyError, configparser.Error) as error:
        print(f"FAIL: {error}", file=sys.stderr)
        return 1
    print("PASS: " + json.dumps(result))
    return 0


if __name__ == "__main__":
    sys.exit(main())
