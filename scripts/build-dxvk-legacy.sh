#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Build the 64-bit DXVK Legacy variant without touching a Proton or game prefix.
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
base=2cae043bdf767c8a7a2e0ee8d41537acfe773e8e
cache="${DXVK_LEGACY_CACHE:-$root/.work/dxvk-build}"
out="${DXVK_OUTPUT_DIR:-$root/dist/dxvk-legacy-2cae043-dfr}"
if [[ $# -gt 1 || ( $# -eq 1 && $1 != --prepare-only ) ]]; then
  echo "Usage: $0 [--prepare-only]" >&2
  exit 2
fi
if [[ ! -e "$cache/.git" ]]; then
  echo "Set DXVK_LEGACY_CACHE to a DXVK clone with its recursive submodules initialized." >&2
  exit 1
fi
mkdir -p "$root/.work"
src=$(mktemp -d "$root/.work/legacy-src.XXXXXXXX")
echo "Source: $src"

# Export gitlinks exactly as recorded, even if the cache is on a different
# release or contains local edits. No checkout, reset or tag in the cache.
export_tree() {
  local repo="$1" revision="$2" dest="$3" hash subpath
  if [[ ! -e "$repo/.git" ]] || ! git -C "$repo" cat-file -e "$revision^{commit}"; then
    echo "Missing $revision in $repo" >&2
    exit 1
  fi
  mkdir -p "$dest"
  git -C "$repo" archive "$revision" | tar -x -C "$dest"
  while read -r hash subpath; do
    export_tree "$repo/$subpath" "$hash" "$dest/$subpath"
  done < <(git -C "$repo" ls-tree -r "$revision" | awk '$1 == "160000" {print $3, $4}')
}
export_tree "$cache" "$base" "$src"

cd "$src"
# Keep git apply from treating this export as a subdirectory of the outer repo.
export GIT_CEILING_DIRECTORIES="$(dirname "$src")"
# Reuse all feature sources, headers and shaders. Hooks into existing DXVK
# files must instead match Legacy's interfaces and synchronization model.
for patch in "$root"/patches/dxvk/*.patch; do
  git apply --whitespace=nowarn --include='src/dxvk/dxvk_gaze_*' \
    --include='src/dxvk/dxvk_wivrn_*' --include='src/dxvk/shaders/dxvk_wivrn_*' "$patch"
done
git apply "$root/patches/dxvk-legacy/0001-legacy-hooks.patch"
cmp src/dxvk/dxvk_gaze_shm.h "$root/shared/gaze_shm.h"
cmp src/dxvk/dxvk_gaze_config.h "$root/shared/gaze_config.h"
[[ ${1:-} != --prepare-only ]] || exit 0

meson setup build-legacy --cross-file build-win64.txt -Dbuildtype=release \
  -Denable_d3d8=false -Denable_d3d9=false -Denable_d3d10=false
ninja -C build-legacy -j "${DXVK_BUILD_JOBS:-4}"
mkdir -p "$out"
cp build-legacy/src/{d3d11/d3d11,dxgi/dxgi}.dll "$out/"
(cd "$out" && sha256sum d3d11.dll dxgi.dll > SHA256SUMS)
echo "Legacy DLLs: $out"
