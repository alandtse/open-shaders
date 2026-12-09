#!/usr/bin/env python3
"""
check-commonlib-prebuilt.py -- Keep the CommonLibSSE prebuilt bundle usable.

CMake only links CommonLib's published bundle when the submodule sits on a clean release tag and
our spdlog build matches the one the bundle was built with. Any mismatch silently falls back to
compiling CommonLib from source (about 22 minutes per MSVC job). This check fails fast instead:

  1. extern/CommonLibSSE-NG must be checked out at a release tag.
  2. Our vcpkg.json spdlog dependency (default-features and features) must equal CommonLib's.

Usage:
    python tools/check-commonlib-prebuilt.py          # CI mode: exit 1 on any mismatch
"""

import json
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SUBMODULE = ROOT / "extern" / "CommonLibSSE-NG"


def dependency_lists(manifest):
    """Yield every dependency list in a vcpkg manifest: top level and per-feature."""
    yield manifest.get("dependencies", [])
    for feature in manifest.get("features", {}).values():
        yield feature.get("dependencies", [])


def spdlog_dependency(manifest):
    """Return (default_features, sorted feature names) of the manifest's spdlog dependency, or None."""
    for dependencies in dependency_lists(manifest):
        for dependency in dependencies:
            if isinstance(dependency, dict) and dependency.get("name") == "spdlog":
                features = sorted(
                    feature if isinstance(feature, str) else feature["name"]
                    for feature in dependency.get("features", [])
                )
                return dependency.get("default-features", True), features
    return None


def spdlog_mismatch(ours, theirs):
    """Return an error message when the two spdlog dependencies would build different backends."""
    if ours is None or theirs is None:
        return None
    if ours == theirs:
        return None
    return (
        f"spdlog differs from CommonLib's: ours default-features={ours[0]} features={ours[1]}, "
        f"CommonLib default-features={theirs[0]} features={theirs[1]}. Set our spdlog entry in "
        f"vcpkg.json to match, or CommonLib's prebuilt bundle is rejected and rebuilt from source."
    )


def git(*args, cwd=SUBMODULE):
    result = subprocess.run(["git", *args], cwd=cwd, capture_output=True, text=True)
    return result.returncode, result.stdout.strip()


def release_tag_at_head():
    """Return a release tag pointing at the submodule's HEAD, or None."""
    code, tag = git("describe", "--tags", "--exact-match")
    if code == 0 and tag:
        return tag
    code, head = git("rev-parse", "HEAD")
    if code != 0:
        return None
    code, refs = git("ls-remote", "--tags", "origin")
    if code != 0:
        return None
    for line in refs.splitlines():
        sha, _, ref = line.partition("\t")
        if sha == head and ref.startswith("refs/tags/"):
            return ref[len("refs/tags/"):].removesuffix("^{}")
    return None


def main():
    errors = []
    if not (SUBMODULE / "vcpkg.json").exists():
        print("extern/CommonLibSSE-NG is not checked out; nothing to verify.")
        return 0

    ours = json.loads((ROOT / "vcpkg.json").read_text(encoding="utf-8"))
    theirs = json.loads((SUBMODULE / "vcpkg.json").read_text(encoding="utf-8"))
    mismatch = spdlog_mismatch(spdlog_dependency(ours), spdlog_dependency(theirs))
    if mismatch:
        errors.append(mismatch)

    tag = release_tag_at_head()
    if tag is None:
        errors.append(
            "extern/CommonLibSSE-NG is not at a release tag, so CMake cannot use the prebuilt bundle. "
            "Pin the submodule to a published CommonLib release tag."
        )

    for error in errors:
        print(f"::error::{error}")
    if not errors:
        print(f"CommonLib prebuilt prerequisites hold (tag {tag}).")
    return 1 if errors else 0


if __name__ == "__main__":
    sys.exit(main())
