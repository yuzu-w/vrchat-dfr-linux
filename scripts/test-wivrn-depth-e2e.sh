#!/usr/bin/env bash
# End-to-end test of the WiVRn depth export in the built DXVK DLLs: an offscreen
# D3D11 probe under Wine renders a known stereo depth scene and flushes like
# Proton's vrclient, and a stand-in WiVRn server checks the published depth.
# Options go to tests/e2e/test_wivrn_depth_e2e.py: --with-vrs, --validate,
# --seconds N, --verbose. Uses a throwaway Wine prefix.
set -euo pipefail
repo_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
dxvk_dir="${DXVK_OUTPUT_DIR:-$repo_dir/dist/dxvk}"
build_dir="${DFR_BUILD_DIR:-$repo_dir/build}/e2e"
work="${DFR_E2E_DIR:-${TMPDIR:-/tmp}/vrchat-dfr-e2e}"
[[ -f "$dxvk_dir/d3d11.dll" ]] || { echo "Build DXVK first: bash scripts/build-dxvk.sh" >&2; exit 1; }
for tool in wine wineserver x86_64-w64-mingw32-g++ python3; do
  command -v "$tool" >/dev/null || { echo "Missing tool: $tool" >&2; exit 1; }
done
mkdir -p "$build_dir" "$work"
x86_64-w64-mingw32-g++ -std=c++17 -O2 -Wall -static -o "$build_dir/d3d11_depth_probe.exe" \
  "$repo_dir/tests/e2e/d3d11_depth_probe.cpp" -ld3d11 -ld3dcompiler -ldxguid

export HOME="$work/home" WINEPREFIX="$work/home/wine" XDG_RUNTIME_DIR="$work/home"
export WINEDEBUG=-all WINEDLLOVERRIDES="mscoree,mshtml="
unset DISPLAY WAYLAND_DISPLAY
mkdir -p "$HOME"
if [[ ! -f "$WINEPREFIX/.update-timestamp" ]]; then
  timeout -k 2 60 wine wineboot -i >/dev/null 2>&1 || true
  wineserver -k >/dev/null 2>&1 || true
  echo disable > "$WINEPREFIX/.update-timestamp"
fi
python3 "$repo_dir/tests/e2e/test_wivrn_depth_e2e.py" --dxvk "$dxvk_dir" \
  --probe "$build_dir/d3d11_depth_probe.exe" --work "$work/wivrn-depth" "$@"
