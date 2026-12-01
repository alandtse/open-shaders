#!/usr/bin/env bash
# Stage the prepared ./ShaderCache tree at its installed read-only path.
#
# Usage: package-shader-cache.sh <output.7z>
set -euo pipefail

stage="$(mktemp -d)"
trap 'rm -rf "$stage"' EXIT
mkdir -p "$stage/SKSE/Plugins/CommunityShaders"
cp -R ./ShaderCache "$stage/SKSE/Plugins/CommunityShaders/PrecompiledShaderCache"
(cd "$stage" && 7z a -t7z -mx=7 cache.7z SKSE)
mv -- "$stage/cache.7z" "$1"
