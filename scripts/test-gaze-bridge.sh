#!/usr/bin/env bash
set -euo pipefail
repo_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
build_dir="${DFR_BUILD_DIR:-$repo_dir/build}"
mkdir -p "$build_dir"
python3 - "$repo_dir" "$build_dir" <<'PY'
from pathlib import Path
import sys
root, build = Path(sys.argv[1]), Path(sys.argv[2])
patch = next((root / 'patches/dxvk').glob('0001-*.patch')).read_text()
section = patch.split('+++ b/src/dxvk/dxvk_gaze_shm.h\n', 1)[1].split('diff --git ', 1)[0]
embedded = ''.join(line[1:] + '\n' for line in section.splitlines() if line.startswith('+'))
assert embedded == (root / 'shared/gaze_shm.h').read_text(), 'DXVK protocol header differs from canonical ABI'
for name in ('dxvk_gaze_buffer.h', 'dxvk_gaze_map.h', 'dxvk_gaze_config.h', 'dxvk_gaze_filter.h'):
    section = patch.split(f'+++ b/src/dxvk/{name}\n', 1)[1].split('diff --git ', 1)[0]
    header = ''.join(line[1:] + '\n' for line in section.splitlines() if line.startswith('+'))
    (build / name).write_text(header)
    if name == 'dxvk_gaze_config.h':
        assert header == (root / 'shared/gaze_config.h').read_text(), 'DXVK config header differs from shared/gaze_config.h'
wivrn_patch = next((root / 'patches/dxvk').glob('0003-*.patch')).read_text()
for name in ('dxvk_wivrn_depth_shm.h', 'dxvk_wivrn_depth_pose.h'):
    section = wivrn_patch.split(f'+++ b/src/dxvk/{name}\n', 1)[1].split('diff --git ', 1)[0]
    header = ''.join(line[1:] + '\n' for line in section.splitlines() if line.startswith('+'))
    (build / name).write_text(header)
mv_patch = next((root / 'patches/dxvk').glob('0005-*.patch')).read_text()
v3_dir = build / 'v3'
v3_dir.mkdir(exist_ok=True)
info_sec = mv_patch.split('+++ b/src/dxvk/dxvk_wivrn_avatar_mv_info.h\n', 1)[1].split('diff --git ', 1)[0]
(v3_dir / 'dxvk_wivrn_avatar_mv_info.h').write_text(
    ''.join(line[1:] + '\n' for line in info_sec.splitlines() if line.startswith('+')))
# Apply unified diff hunks for dxvk_wivrn_depth_shm.h on top of 0003
import re
shm_lines = (build / 'dxvk_wivrn_depth_shm.h').read_text().splitlines(keepends=True)
shm_sec = mv_patch.split('+++ b/src/dxvk/dxvk_wivrn_depth_shm.h\n', 1)[1].split('diff --git ', 1)[0]
out_lines = []
src_idx = 0
for line in shm_sec.splitlines(keepends=True):
    m = re.match(r'^@@ -(\d+)(?:,(\d+))? \+(\d+)(?:,(\d+))? @@', line)
    if m:
        hunk_start = int(m.group(1)) - 1
        out_lines.extend(shm_lines[src_idx:hunk_start])
        src_idx = hunk_start
    elif line.startswith(' '):
        assert shm_lines[src_idx] == line[1:], f'context mismatch at line {src_idx + 1}'
        out_lines.append(line[1:])
        src_idx += 1
    elif line.startswith('-'):
        assert shm_lines[src_idx] == line[1:], f'delete mismatch at line {src_idx + 1}'
        src_idx += 1
    elif line.startswith('+'):
        out_lines.append(line[1:])
out_lines.extend(shm_lines[src_idx:])
(v3_dir / 'dxvk_wivrn_depth_shm.h').write_text(''.join(out_lines))
PY
common=(-std=c++17 -O2 -Wall -Wextra -Wno-missing-field-initializers)
"${CXX:-c++}" "${common[@]}" "$repo_dir/tests/gaze_unit.cpp" -o "$build_dir/gaze-unit"
"$build_dir/gaze-unit"
"${CXX:-c++}" "${common[@]}" -I"$build_dir" "$repo_dir/tests/gaze_buffer_unit.cpp" -o "$build_dir/gaze-buffer-unit"
"$build_dir/gaze-buffer-unit"
"${CXX:-c++}" "${common[@]}" -pthread -I"$build_dir" "$repo_dir/tests/gaze_map_unit.cpp" -o "$build_dir/gaze-map-unit"
"$build_dir/gaze-map-unit"
"${CXX:-c++}" "${common[@]}" -I"$build_dir" "$repo_dir/tests/gaze_config_unit.cpp" -o "$build_dir/gaze-config-unit"
"$build_dir/gaze-config-unit"
"${CXX:-c++}" "${common[@]}" -I"$build_dir" "$repo_dir/tests/gaze_filter_unit.cpp" -o "$build_dir/gaze-filter-unit"
"$build_dir/gaze-filter-unit"
"${CXX:-c++}" "${common[@]}" -I"$build_dir" "$repo_dir/tests/wivrn_depth_pose_unit.cpp" -o "$build_dir/wivrn-depth-pose-unit"
"$build_dir/wivrn-depth-pose-unit"
"${CXX:-c++}" "${common[@]}" -I"$build_dir/v3" "$repo_dir/tests/wivrn_avatar_mv_unit.cpp" -o "$build_dir/wivrn-avatar-mv-unit"
"$build_dir/wivrn-avatar-mv-unit"
"${CXX:-c++}" "${common[@]}" "$repo_dir/tools/openxr-gaze-bridge.cpp" \
  "$repo_dir/tests/fake_openxr.cpp" -pthread -o "$build_dir/gaze-bridge-fake"
python3 "$repo_dir/tests/test_gaze_bridge.py" "$build_dir/gaze-bridge-fake"
"${CXX:-c++}" "${common[@]}" "$repo_dir/tools/dfrctl.cpp" -pthread -o "$build_dir/dfrctl"
bash "$repo_dir/tests/test_dfrctl.sh" "$build_dir/dfrctl"
bash "$repo_dir/tests/test_install.sh"
bash "$repo_dir/tests/test_doctor.sh"
bash "$repo_dir/tests/test_variant_patches.sh"
bash "$repo_dir/tests/test_dev_container.sh"
# The benchmark refuses a case DXVK would ignore, before it starts anything.
if python3 "$repo_dir/tests/e2e/test_dxvk_e2e.py" --dxvk - --probe - --writer - --work "$build_dir/bench-args" \
    --bench 45,65,3x3 2>"$build_dir/bench-args.log"; then
  echo "--bench accepted mid=3x3" >&2; exit 1
fi
grep -q 'not 3x3' "$build_dir/bench-args.log"
echo "bench argument tests passed"
