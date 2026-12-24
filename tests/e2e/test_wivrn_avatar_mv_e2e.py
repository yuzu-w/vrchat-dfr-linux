#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""End-to-end test suite for WiVRn VRChat Avatar Residual MV (WVD1 v3 + v2 compat).

Exercises:
  1. Dual-magic DXBC recognition + Frame 2 residual MV sign self-test
     (+10% right -> dx=+0.20, +10% down -> dy=+0.20), stationary INT16_MIN
     sentinel, moving camera cancellation, flipY=0/1, 4x MSAA, SPI 2-layer,
     R16G16B16A16_SFLOAT positions, and row_major shader packing.
  2. Outfit toggle (skip 2 frames then resume -> skip 1st resumed frame, resume next).
  3. BlendShape sudden vertex jump (>0.35m -> discarded, then recovers).
  4. Foreground world occluder + alpha-cutout hole discarded by scene depth gate.
  5. Same-frame duplicate (IB, firstIndex, indexCount) marked ambiguous and skipped.
  6. Large shared DynamicVBO (>131k verts) async IB [minV, maxV] scan.
  7. WVD1 v2 server backwards compatibility (no crash, no OOB SHM writes).
  8. Khronos Vulkan Validation Layer (--validate) with 0 errors.
"""

from __future__ import annotations

import argparse
import ctypes
import math
import mmap
import os
import re
import socket
import struct
import subprocess
import sys
import time
from pathlib import Path

SHM_MAGIC = 0x31445657
NUM_SLOTS = 4
MAX_DIM = 512
MAX_PIXELS = MAX_DIM * MAX_DIM * 2
MAX_MV_SAMPLES = MAX_DIM * MAX_DIM * 2
SLOTS_OFFSET = 128

SLOT_HDR_V2_SIZE = 192
SLOT_V2_STRIDE = SLOT_HDR_V2_SIZE + MAX_PIXELS * 2
SHM_V2_SIZE = SLOTS_OFFSET + NUM_SLOTS * SLOT_V2_STRIDE

SLOT_HDR_V3_SIZE = 256
SLOT_V3_MV_OFF = SLOT_HDR_V3_SIZE + MAX_PIXELS * 2
SLOT_V3_STRIDE = SLOT_V3_MV_OFF + MAX_MV_SAMPLES * 4
SHM_V3_SIZE = SLOTS_OFFSET + NUM_SLOTS * SLOT_V3_STRIDE

assert SLOT_V3_MV_OFF == 1048832
assert SLOT_V3_STRIDE == 3145984
assert SHM_V3_SIZE == 12584064

UDP_MAGIC = 0x50445657
SERVER_CTRL_FMT = "<IIIIHHBBBBQqIIq2I"
SLOT_HDR_V2_FMT = "<IIQqQHHBBH2f2fII24fIf2f2f2I"
SLOT_HDR_V3_FMT = "<IIQqQHHBBH2f2fII24fIf2f2fII8HHH fII8I".replace(" ", "")
assert struct.calcsize(SLOT_HDR_V2_FMT) == SLOT_HDR_V2_SIZE
assert struct.calcsize(SLOT_HDR_V3_FMT) == SLOT_HDR_V3_SIZE

FLAG_VALID = 1 << 0
FLAG_HAS_RESIDUAL_MV = 1 << 8
INT16_MIN = -32768


class MockServer:
    def __init__(self, path: Path, version: int, width: int, height: int, port: int, divider: int = 2):
        self.version = version
        self.shm_size = SHM_V3_SIZE if version == 3 else SHM_V2_SIZE
        with open(path, "wb") as f:
            f.truncate(self.shm_size)
        self.fd = os.open(path, os.O_RDWR)
        self.mm = mmap.mmap(self.fd, self.shm_size)
        struct.pack_into(
            SERVER_CTRL_FMT, self.mm, 0,
            SHM_MAGIC, version, self.shm_size, 1,
            width, height, 1, 12, divider, 0,
            1, 0, os.getpid(), 0, 7_000_000_000_000, 0, 0,
        )
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.sock.bind(("127.0.0.1", port))
        self.sock.setblocking(False)

    def bump_frame(self, fid: int) -> None:
        # pack_into clears its destination before writing. Use aligned stores
        # like the real producer on the x86-64 Wine test host.
        ctypes.c_int64.from_buffer(self.mm, 48).value = 7_000_000_000_000 + fid * 1000
        ctypes.c_uint64.from_buffer(self.mm, 24).value = fid

    def drain_pings(self) -> None:
        while True:
            try:
                self.sock.recv(64)
            except BlockingIOError:
                return

    def read_latest(self):
        seq = struct.unpack_from("<Q", self.mm, 64 + 16)[0]
        if seq == 0:
            return None
        slot_idx = seq % NUM_SLOTS
        if self.version == 2:
            off = SLOTS_OFFSET + slot_idx * SLOT_V2_STRIDE
            s1 = struct.unpack_from("<I", self.mm, off)[0]
            if s1 & 1:
                return None
            hdr = struct.unpack_from(SLOT_HDR_V2_FMT, self.mm, off)
            s2 = struct.unpack_from("<I", self.mm, off)[0]
            if s1 != s2 or hdr[2] != seq:
                return None
            return {"seq": seq, "flags": hdr[1], "w": hdr[5], "h": hdr[6]}

        off = SLOTS_OFFSET + slot_idx * SLOT_V3_STRIDE
        s1 = struct.unpack_from("<I", self.mm, off)[0]
        if s1 & 1:
            return None
        hdr = struct.unpack_from(SLOT_HDR_V3_FMT, self.mm, off)
        mv_payload_bytes = hdr[47]
        bbox0 = hdr[48:52]
        bbox1 = hdr[52:56]
        mv_w, mv_h = hdr[56], hdr[57]
        mv_max_abs = hdr[58]
        mv_draws = hdr[59]
        mv_skipped = hdr[60]
        mv_raw = bytes(self.mm[off + SLOT_V3_MV_OFF: off + SLOT_V3_MV_OFF + mv_payload_bytes])
        s2 = struct.unpack_from("<I", self.mm, off)[0]
        if s1 != s2 or hdr[2] != seq:
            return None
        return {
            "seq": seq,
            "flags": hdr[1],
            "w": hdr[5],
            "h": hdr[6],
            "left_view": hdr[16:28],
            "pose_flags": hdr[40],
            "mv_flags": hdr[46],
            "mv_payload_bytes": mv_payload_bytes,
            "bbox": (bbox0, bbox1),
            "mv_w": mv_w,
            "mv_h": mv_h,
            "mv_max_abs": mv_max_abs,
            "mv_draws": mv_draws,
            "mv_skipped": mv_skipped,
            "mv_raw": mv_raw,
        }

    def close(self) -> None:
        struct.pack_into("<I", self.mm, 12, 0)
        self.mm.close()
        os.close(self.fd)
        self.sock.close()


def unpack_mv_grid(frame: dict):
    """Unpacks tight bbox-packed mv_pixels into full per-eye grids of (qx, qy) int16 tuples."""
    w, h = frame["mv_w"], frame["mv_h"]
    grids = [[[(0, 0)] * w for _ in range(h)] for _ in range(2)]
    raw = frame["mv_raw"]
    expected_bytes = 0
    for eye in range(2):
        x0, y0, x1, y1 = frame["bbox"][eye]
        if x0 < x1 and y0 < y1:
            expected_bytes += (x1 - x0) * (y1 - y0) * 4
    if len(raw) != expected_bytes:
        raise AssertionError(f"mv_payload_bytes mismatch: got {len(raw)}, expected {expected_bytes}")
    vals = struct.unpack(f"<{len(raw) // 2}h", raw) if raw else ()
    pos = 0
    for eye in range(2):
        x0, y0, x1, y1 = frame["bbox"][eye]
        if x0 < x1 and y0 < y1:
            for y in range(y0, y1):
                for x in range(x0, x1):
                    grids[eye][y][x] = (vals[pos], vals[pos + 1])
                    pos += 2
    return grids


def check_mv_region(frame: dict, exp_dx: float | None, exp_dy: float | None,
                    expect_sentinel: bool = False, tol: float = 0.015) -> list[str]:
    errs = []
    if not (frame["flags"] & FLAG_HAS_RESIDUAL_MV):
        errs.append(f"seq {frame['seq']}: FLAG_HAS_RESIDUAL_MV missing")
        return errs
    if abs(frame["mv_max_abs"] - 2.0) > 1e-4:
        errs.append(f"seq {frame['seq']}: mv_max_abs={frame['mv_max_abs']}, expected 2.0")
    grids = unpack_mv_grid(frame)
    for eye in range(2):
        x0, y0, x1, y1 = frame["bbox"][eye]
        if not (x0 < x1 and y0 < y1):
            errs.append(f"seq {frame['seq']} eye {eye}: empty bbox")
            continue
        # Sample interior of bbox to avoid rasterization edge pixels
        valid_samples = 0
        sentinel_samples = 0
        dx_sum = dy_sum = 0.0
        bad = 0
        for y in range(y0 + 2, max(y0 + 2, y1 - 2)):
            for x in range(x0 + 2, max(x0 + 2, x1 - 2)):
                qx, qy = grids[eye][y][x]
                if qx == 0 and qy == 0:
                    continue
                if qx == INT16_MIN and qy == INT16_MIN:
                    sentinel_samples += 1
                    continue
                dx = (qx / 32767.0) * frame["mv_max_abs"]
                dy = (qy / 32767.0) * frame["mv_max_abs"]
                dx_sum += dx
                dy_sum += dy
                valid_samples += 1
                if not expect_sentinel and (abs(dx - exp_dx) > tol or abs(dy - exp_dy) > tol):
                    bad += 1
        if expect_sentinel:
            if sentinel_samples < 20 or valid_samples != 0:
                errs.append(
                    f"seq {frame['seq']} eye {eye}: expected INT16_MIN sentinel pixels, got {sentinel_samples} "
                    f"(non-zero={valid_samples})"
                )
        else:
            if valid_samples < 20:
                errs.append(
                    f"seq {frame['seq']} eye {eye}: too few valid MV pixels ({valid_samples}, sentinel={sentinel_samples})"
                )
            elif bad > valid_samples * 0.05:
                avg_dx = dx_sum / valid_samples
                avg_dy = dy_sum / valid_samples
                errs.append(
                    f"seq {frame['seq']} eye {eye}: MV=({avg_dx:+.4f},{avg_dy:+.4f}) "
                    f"expected=({exp_dx:+.4f},{exp_dy:+.4f}), bad={bad}/{valid_samples}"
                )
    return errs


def run_probe_case(args, name: str, mode: str, *,
                   version: int = 3, samples: int = 1, reversed_z: bool = True,
                   flip_y: bool = False, spi: bool = False, fp16: bool = False,
                   row_major: bool = False, frames: int = 10, sleep_ms: int = 35,
                   check_status: bool = False, clone_history: bool = False, capable: bool = False, absolute: bool = True,
                   reuse: str = "none", enable_mv: bool = True):
    work = Path(args.work) / name
    work.mkdir(parents=True, exist_ok=True)
    shm = work / "wivrn_ext_depth"
    Path(str(shm) + ".status").unlink(missing_ok=True)
    port = 29122
    server = MockServer(shm, version, 96, 96, port, divider=2)

    if capable:
        struct.pack_into("<I", server.mm, 56, 1)  # ServerControl.mvCapabilities
    env = {k: v for k, v in os.environ.items() if not k.startswith("DXVK_")}
    env.update(
        WINEDEBUG="-all",
        WINEDLLOVERRIDES="d3d11,dxgi=n;mscoree,mshtml=",
        DXVK_LOG_LEVEL="info",
        DXVK_LOG_PATH=str(work),
        DXVK_WIVRN_DEPTH="1",
        DXVK_WIVRN_DEPTH_LOG="0" if mode == "shared_first" else "1",
        DXVK_WIVRN_DEPTH_FILE=str(shm),
        DXVK_WIVRN_DEPTH_UDP_PORT=str(port),
        DXVK_WIVRN_DEPTH_FLIP_Y="1" if flip_y else "0",
        DXVK_WIVRN_DEPTH_NEAR="0.1",
        DXVK_WIVRN_DEPTH_FAR="100.0",
        DXVK_WIVRN_AVATAR_MV="1" if enable_mv else "0",
        DXVK_WIVRN_AVATAR_MV_CLONE_HISTORY="1" if clone_history else "0",
        DXVK_WIVRN_AVATAR_MV_ABSOLUTE="1" if absolute else "0",
        DXVK_WIVRN_AVATAR_MV_STATS="1" if mode == "walk" else "0",
    )
    if args.with_vrs:
        env.update(DXVK_GAZE_VRS="1", DXVK_GAZE_FMT="97", DXVK_GAZE_FAKE="fixed")
    if args.validate:
        env.update(
            VK_INSTANCE_LAYERS="VK_LAYER_KHRONOS_validation",
            VK_KHRONOS_VALIDATION_LOG_FILENAME=str(work / "validation.log"),
        )
        (work / "validation.log").unlink(missing_ok=True)

    for dll in ("d3d11.dll", "dxgi.dll"):
        (work / dll).write_bytes((Path(args.dxvk) / dll).read_bytes())
    probe = work / "probe.exe"
    probe.write_bytes(Path(args.probe).read_bytes())

    out_path = work / "probe.out"
    with open(out_path, "wb") as out_file:
        proc = subprocess.Popen(
            [
                "wine", str(probe), mode,
                str(samples), "1" if reversed_z else "0", "1" if flip_y else "0",
                "1" if spi else "0", "1" if fp16 else "0", "1" if row_major else "0",
                str(frames), str(sleep_ms), "1" if args.packed_depth else "0", reuse,
            ],
            cwd=work, env=env, stdout=out_file, stderr=subprocess.STDOUT,
        )

        captured: dict[int, dict] = {}
        fid = 1
        deadline = time.monotonic() + 60.0
        while proc.poll() is None and time.monotonic() < deadline:
            fid += 1
            server.bump_frame(fid)
            server.drain_pings()
            item = server.read_latest()
            if item and item["seq"] not in captured:
                captured[item["seq"]] = item
            time.sleep(0.001)

        if proc.poll() is None:
            proc.kill()
        proc.wait(timeout=20)
        # One final poll for the last frame
        item = server.read_latest()
        if item and item["seq"] not in captured:
            captured[item["seq"]] = item

    subprocess.run(["wineserver", "-k"], stderr=subprocess.DEVNULL)
    server.close()

    errors: list[str] = []
    out_text = out_path.read_text(errors="replace")
    if proc.returncode != 0:
        errors.append(f"probe exited with {proc.returncode}: {out_text.strip()[-400:]}")

    if args.validate:
        vlog = work / "validation.log"
        vtext = vlog.read_text(errors="replace") if vlog.exists() else ""
        if not vlog.exists():
            errors.append("missing validation log")
        issues = set()
        for line in vtext.splitlines():
            if "Validation Error" in line or "SYNC-HAZARD" in line:
                tag = re.search(r"(?:VUID|SYNC-HAZARD)-[\w-]+", line)
                issues.add(tag.group() if tag else line[:100])
        if issues:
            errors.append(f"validation errors: {', '.join(sorted(issues)[:8])}")

    if check_status:
        st_path = Path(str(shm) + ".status")
        if not st_path.exists():
            errors.append("missing .status file")
        else:
            st = st_path.read_text(errors="replace")
            for key in ("last_published_seq=", "avatar_shaders=", "avatar_draws=", "avatar_replayed=",
                        "avatar_skipped=", "avatar_ambiguous=", "avatar_buf_snapshots=",
                        "avatar_buf_version_skips=", "avatar_ib_tail_trimmed=",
                        "avatar_pool_scan_invalidations=", "mv_bbox0=", "mv_bbox1="):
                if key not in st:
                    errors.append(f".status missing field {key}")
            fields_all = dict(s.split("=", 1) for s in st.splitlines() if "=" in s)
            if int(fields_all.get("last_published_seq", "0")) <= 0:
                errors.append(f"expected positive last_published_seq, got {fields_all.get('last_published_seq')}")
            if reuse in ("vb", "ib") and int(fields_all.get("avatar_buf_snapshots", "0")) <= 0:
                errors.append(f"expected avatar_buf_snapshots > 0 for reuse={reuse}, got {fields_all.get('avatar_buf_snapshots')}")
            if reuse == "ib_tail" and enable_mv and int(fields_all.get("avatar_ib_tail_trimmed", "0")) <= 0:
                errors.append(f"expected avatar_ib_tail_trimmed > 0 for ib_tail, got {fields_all.get('avatar_ib_tail_trimmed')}")
            if mode in ("dynvbo_gap", "dynvbo_ib_rewrite") and int(fields_all.get("avatar_pool_scan_invalidations", "0")) <= 0:
                errors.append(f"expected avatar_pool_scan_invalidations > 0 for {mode}, got {fields_all.get('avatar_pool_scan_invalidations')}")

            if args.with_vrs and name == "basic-1x-noflip" and "vrs=1" not in st:
                errors.append("no VRS attachment observed during avatar replay")
            if mode.startswith("clear_"):
                fields = dict(s.split("=", 1) for s in st.splitlines() if "=" in s)
                rejected = mode in ("clear_scissor", "clear_viewport", "clear_instances")
                protected = mode in ("clear_28", "clear_48", "clear_tail")
                via = "submit" if rejected or mode in ("clear_dense", "clear_explicit") else "pre_clear"
                if "via=" + via not in fields.get("chosen", ""):
                    errors.append(f"expected {via}, got {fields.get('chosen')}")
                for key, positive in (("draw_clear", not rejected and mode != "clear_explicit"),
                                      ("draw_clear_rejected", rejected), ("avatar_stage_kept", protected)):
                    if key not in fields or (int(fields[key]) > 0) != positive:
                        errors.append(f"unexpected {key}={fields.get(key)}")
            if mode in ("shared_legacy", "shared_hint", "shared_conflict"):
                status = dict(s.split("=", 1) for s in st.splitlines() if "=" in s)
                if int(status.get("avatar_other_camera", "0")) <= 0 or status.get("avatar_ambiguous") != "0":
                    errors.append("foreign camera was not isolated before duplicate detection")
                if (int(status.get("screen_choices", "0")) > 0) != (mode == "shared_hint"):
                    errors.append("unexpected use of the screen position hint")
            if mode.startswith("camera_"):
                totals = next((s for s in st.splitlines() if s.startswith("vrc_normal=")), "")
                if mode == "camera_globals":
                    expected = ["vrc_normal=2 ", "vrc_photo=2 ", "vrc_face=2 ", "vrc_invalid=4 ",
                                "modes=(1,0,0)", "screen_pos=(11,12,-13)", "screen_rot=(0,0,0,1)",
                                "mirror_pos=(21,-22,23)"]
                    if not all(key in totals for key in expected) or "vrc_mirror=0 " in totals:
                        errors.append(f"unexpected camera globals {totals!r}")
                    if not any(s.startswith("pass[") and "vrc_mirror=2 " in s for s in st.splitlines()):
                        errors.append("mirror classification missing from depth pass")
                elif mode == "camera_mixed":
                    if (not totals or "vrc_normal=0 " in totals or "vrc_mirror=0 " in totals
                            or "modes=(0,0,0)" not in totals or "last_mirror_pos=(21,-22,23)" not in totals):
                        errors.append(f"unexpected mixed camera totals {totals!r}")
                    if not any(s.startswith("pass[") and "2048x1024" in s
                               and "vrc_normal=2 vrc_mirror=0 " in s for s in st.splitlines()):
                        errors.append("mirror tags leaked into the main view")
                elif not totals.startswith("vrc_normal=0 vrc_mirror=0 vrc_photo=0 vrc_face=0 vrc_invalid=0 "):
                    errors.append("partial globals interpreted as a camera")

    if version == 3:
        for seq, f in captured.items():
            expected = int(capable and absolute and f["mv_payload_bytes"] > 0)
            if f["mv_flags"] != expected:
                errors.append(f"seq {seq}: mv_flags={f['mv_flags']}, expected {expected}")
    if mode.startswith("clear_"):
        if not set(range(1, 7)).issubset(captured):
            errors.append("incomplete draw-clear sequence")
        for seq, f in captured.items():
            if seq == 1:
                continue
            populated = mode not in ("clear_dense", "clear_explicit")
            if f["mv_draws"] != (2 if populated else 0) or bool(f["mv_payload_bytes"]) != populated:
                errors.append(f"seq {seq}: unexpected avatar MV after clear")
                break
    if mode.startswith("shared_"):
        expected = 4 if mode == "shared_same" else 2
        for seq in range(1, 7):
            f = captured.get(seq)
            x = 0 if seq < 5 else 0.2 if seq == 5 else 0.5
            if not f or not (f["pose_flags"] & 1) or abs(f["left_view"][3] + x - .032) > .001:
                errors.append(f"seq {seq}: missing or wrong stereo camera")
                break
            if seq > 1 and (f["mv_draws"] != expected or f["mv_skipped"]):
                errors.append(f"seq {seq}: replayed={f['mv_draws']} skipped={f['mv_skipped']} expected={expected}")
                break
    if mode == "walk" and 2 not in captured:
        errors.append("missing walk frame seq 2")
    elif mode == "walk":
        if absolute:
            errors += check_mv_region(captured[2], 0, 0, expect_sentinel=True)
        elif captured[2]["mv_payload_bytes"] != 0:
            errors.append("walk: expected 0.9 NDC residual to be rejected")
        logs = "".join(p.read_text(errors="replace") for p in work.glob("*d3d11.log"))
        line = next((s for s in logs.splitlines() if "WivrnAvatarMV fseq=2 " in s), "")
        if not line or ("magnitude=0 " in line) != absolute:
            errors.append(f"walk: unexpected rejection statistics {line!r}")
    return captured, errors, work


def verify_basic(captured: dict[int, dict]) -> list[str]:
    errs = []
    for seq in range(1, 7):
        if seq not in captured:
            errs.append(f"missing frame seq {seq} (got {sorted(captured.keys())})")
            return errs

    # Frame 0 (seq 1): first frame skipped
    f1 = captured[1]
    if f1["mv_draws"] != 0 or f1["mv_skipped"] < 2 or f1["mv_payload_bytes"] != 0:
        errs.append(f"seq 1 (first frame): draws={f1['mv_draws']} skipped={f1['mv_skipped']} bytes={f1['mv_payload_bytes']}")

    # Frame 1 (seq 2): +10% right -> dx = +0.20, dy = 0.00
    f2 = captured[2]
    if f2["mv_draws"] != 2:
        errs.append(f"seq 2: expected mv_draws=2, got {f2['mv_draws']}")
    errs += check_mv_region(f2, +0.20, 0.00)

    # Frame 2 (seq 3): +10% down -> dx = 0.00, dy = +0.20
    errs += check_mv_region(captured[3], 0.00, +0.20)

    # Frame 3 (seq 4): stationary -> INT16_MIN sentinel
    errs += check_mv_region(captured[4], 0.0, 0.0, expect_sentinel=True)

    # Frame 4 (seq 5): camera moves + local vertex shift -0.20m -> dx = -0.10, dy = 0.00
    if f2["mv_flags"] & 1:
        errs += check_mv_region(captured[5], -0.20, 0.00)
        errs += check_mv_region(captured[6], -0.15, 0.00)
        return errs
    errs += check_mv_region(captured[5], -0.10, 0.00)

    # Frame 5 (seq 6): pure camera movement, avatar static in world -> INT16_MIN (0 residual!)
    errs += check_mv_region(captured[6], 0.0, 0.0, expect_sentinel=True)
    return errs


def verify_toggle(captured: dict[int, dict]) -> list[str]:
    errs = []
    for seq in range(1, 8):
        if seq not in captured:
            return [f"missing frame seq {seq} (got {sorted(captured.keys())})"]
    errs += check_mv_region(captured[2], +0.10, 0.00)
    errs += check_mv_region(captured[3], +0.10, 0.00)
    # Frames 3..4 (seq 4..5): outfit toggled off
    for s in (4, 5):
        if captured[s]["mv_draws"] != 0 or captured[s]["mv_payload_bytes"] != 0:
            errs.append(f"seq {s} (off): draws={captured[s]['mv_draws']} bytes={captured[s]['mv_payload_bytes']}")
    # Frame 5 (seq 6): resumed -> MUST skip replay!
    f6 = captured[6]
    if f6["mv_draws"] != 0 or f6["mv_skipped"] < 2 or f6["mv_payload_bytes"] != 0:
        errs.append(f"seq 6 (resumed 1st frame): expected skip, got draws={f6['mv_draws']} skipped={f6['mv_skipped']} bytes={f6['mv_payload_bytes']}")
    # Frame 6 (seq 7): next frame -> MUST immediately resume accurate MV (+0.20, 0.00)
    f7 = captured[7]
    if f7["mv_draws"] != 2:
        errs.append(f"seq 7 (resumed 2nd frame): expected mv_draws=2, got {f7['mv_draws']}")
    errs += check_mv_region(f7, +0.20, 0.00)
    return errs


def verify_blendshape_jump(captured: dict[int, dict]) -> list[str]:
    errs = []
    for seq in range(1, 5):
        if seq not in captured:
            return [f"missing frame seq {seq}"]
    # seq 2: small shift (+0.10, 0)
    errs += check_mv_region(captured[2], +0.10, 0.00)
    # seq 3: jump > 0.35m -> replayed (mv_draws==2), all pixels discarded (mv_payload_bytes==0)!
    f3 = captured[3]
    if f3["mv_draws"] != 2 or f3["mv_payload_bytes"] != 0 or (f3["flags"] & FLAG_HAS_RESIDUAL_MV):
        errs.append(
            f"seq 3 (jump > 0.35m): expected draws=2 & discarded payload=0, "
            f"got draws={f3['mv_draws']} bytes={f3['mv_payload_bytes']} bbox={f3['bbox']}"
        )
    # seq 4: recovers with (-0.10, 0)
    errs += check_mv_region(captured[4], -0.10, 0.00)
    return errs


def verify_occlude_cutout(captured: dict[int, dict]) -> list[str]:
    errs = []
    if 2 not in captured:
        return ["missing frame seq 2"]
    f2 = captured[2]
    if not (f2["flags"] & FLAG_HAS_RESIDUAL_MV):
        return ["seq 2: FLAG_HAS_RESIDUAL_MV missing"]
    grids = unpack_mv_grid(f2)
    w, h = f2["mv_w"], f2["mv_h"]
    mid_x, mid_y = w // 2, h // 2

    for eye in range(2):
        # 1. Left half (x in [mid_x - 16, mid_x - 4], y in [mid_y - 12, mid_y + 12]): occluded by z=1m blocker -> MUST be (0,0)
        occ_leak = 0
        for y in range(mid_y - 12, mid_y + 12):
            for x in range(mid_x - 16, mid_x - 4):
                if grids[eye][y][x] != (0, 0):
                    occ_leak += 1
        if occ_leak > 0:
            errs.append(f"eye {eye}: foreground-occluded region leaked {occ_leak} non-zero MV pixels")

        # 2. Bottom-right quadrant (x in [mid_x + 4, mid_x + 16], y in [mid_y + 4, mid_y + 16]): alpha-cutout hole -> MUST be (0,0)
        cutout_leak = 0
        for y in range(mid_y + 4, mid_y + 16):
            for x in range(mid_x + 4, mid_x + 16):
                if grids[eye][y][x] != (0, 0):
                    cutout_leak += 1
        if cutout_leak > 0:
            errs.append(f"eye {eye}: alpha-cutout hole leaked {cutout_leak} non-zero MV pixels")

        # 3. Top-right quadrant (x in [mid_x + 4, mid_x + 16], y in [mid_y - 16, mid_y - 4]): visible opaque -> dx = +0.05!
        vis_ok = 0
        vis_tot = 0
        for y in range(mid_y - 16, mid_y - 4):
            for x in range(mid_x + 4, mid_x + 16):
                qx, qy = grids[eye][y][x]
                vis_tot += 1
                if qx != 0 or qy != 0:
                    dx = (qx / 32767.0) * f2["mv_max_abs"]
                    dy = (qy / 32767.0) * f2["mv_max_abs"]
                    if abs(dx - 0.05) < 0.015 and abs(dy) < 0.015:
                        vis_ok += 1
        if vis_ok < vis_tot * 0.8:
            errs.append(f"eye {eye}: visible top-right quadrant only {vis_ok}/{vis_tot} matched dx=+0.05")
    return errs


def verify_clone_one_eye(captured: dict[int, dict]) -> list[str]:
    for seq in (3, 4, 5):
        if seq not in captured:
            return [f"seq {seq}: missing asymmetric clone"]
        f = captured[seq]
        if f["mv_draws"] != 1 or f["mv_skipped"] != 2 or any(f["bbox"][0]) or not any(f["bbox"][1]):
            return [f"seq {seq}: ambiguous eye must skip, single instance eye should continue"]
    return []


def verify_clone_history(captured: dict[int, dict], survivor=False) -> list[str]:
    if any(i not in captured for i in range(1, 8)):
        return ["missing frames in the clone visibility sequence"]
    errs = []
    for seq in range(2, 8):
        f = captured[seq]
        if seq == 6 and survivor:
            if f["mv_draws"] or f["mv_payload_bytes"]:
                errs.append("clone survivor inherited motion from original")
            continue
        if f["mv_draws"] != 2 or f["mv_skipped"] != (2 if 3 <= seq <= 5 else 0):
            errs.append(f"seq {seq}: unexpected duplicate selection")
        errs += check_mv_region(f, 0, 0, expect_sentinel=True)
        if seq <= 5 and f["bbox"] != captured[2]["bbox"]:
            errs.append(f"seq {seq}: original bbox changed when clone visible")
    return errs


def verify_clone_toggle(captured: dict[int, dict]) -> list[str]:
    # Characterise the conservative fallback: even a spatially separate clone
    # suppresses the original's valid zero motion until history is primed again.
    if any(i not in captured for i in range(1, 8)):
        return ["missing frames in the clone visibility sequence"]
    errs = []
    for seq in (2, 7):
        errs += check_mv_region(captured[seq], 0, 0, expect_sentinel=True)
    for seq in (3, 4, 5, 6):
        f = captured[seq]
        if f["mv_draws"] or f["mv_payload_bytes"] or f["mv_skipped"] < (4 if seq < 6 else 2):
            errs.append(f"seq {seq}: unexpected clone replay or cross-instance history")
    return errs


def verify_ambiguous(captured: dict[int, dict], work: Path) -> list[str]:
    errs = []
    if len(captured) < 4:
        return [f"too few frames: {len(captured)}"]
    for seq, f in sorted(captured.items()):
        if f["mv_draws"] != 0 or f["mv_payload_bytes"] != 0 or f["mv_skipped"] < 4:
            errs.append(
                f"seq {seq}: expected ambiguous skip (draws=0, skipped>=4, bytes=0), "
                f"got draws={f['mv_draws']} skipped={f['mv_skipped']} bytes={f['mv_payload_bytes']}"
            )
            break
    st_path = work / "wivrn_ext_depth.status"
    if st_path.exists():
        st = st_path.read_text(errors="replace")
        for line in st.splitlines():
            if line.startswith("avatar_ambiguous="):
                val = int(line.split("=", 1)[1].strip())
                if val <= 0:
                    errs.append(f".status avatar_ambiguous={val}, expected > 0")
                break
    return errs


def verify_dynamic_vbo(captured: dict[int, dict]) -> list[str]:
    errs = []
    for seq in range(1, 5):
        if seq not in captured:
            return [f"missing frame seq {seq}"]
    # seq 1: async ib_minmax scan; seq 2: 1st compact extract; seq 3: replay dx = +0.20!
    if captured[1]["mv_draws"] != 0 or captured[2]["mv_draws"] != 0:
        errs.append(f"expected seq 1 & 2 skipped during scan/prime, got draws=({captured[1]['mv_draws']},{captured[2]['mv_draws']})")
    if captured[3]["mv_draws"] != 2:
        errs.append(f"seq 3: expected mv_draws=2 after DynamicVBO scan, got {captured[3]['mv_draws']}")
    errs += check_mv_region(captured[3], +0.20, 0.00)
    return errs


def verify_dynvbo_rescan(captured: dict[int, dict], draws_before: int, draws_after: int, check_center: bool = False) -> list[str]:
    errs = []
    for seq in range(1, 8):
        if seq not in captured:
            return [f"missing frame seq {seq} (got {sorted(captured.keys())})"]
    if captured[1]["mv_draws"] != 0 or captured[2]["mv_draws"] != 0:
        errs.append(f"initial scan/prime unexpected draws=({captured[1]['mv_draws']},{captured[2]['mv_draws']})")
    if captured[3]["mv_draws"] != draws_before:
        errs.append(f"seq 3: expected mv_draws={draws_before}, got {captured[3]['mv_draws']}")
    errs += check_mv_region(captured[3], +0.20, 0.00)
    # seq 4 (frame 3) triggers rescan, seq 5 (frame 4) primes refreshed pool -> both must skip replay!
    if captured[4]["mv_draws"] != 0 or captured[5]["mv_draws"] != 0:
        errs.append(f"rescan/reprime must skip replay, got draws=({captured[4]['mv_draws']},{captured[5]['mv_draws']})")
    if captured[6]["mv_draws"] != draws_after or captured[7]["mv_draws"] != draws_after:
        errs.append(f"post-rescan expected mv_draws={draws_after}, got ({captured[6]['mv_draws']},{captured[7]['mv_draws']})")
    errs += check_mv_region(captured[6], -0.20, 0.00)
    errs += check_mv_region(captured[7], +0.20, 0.00)
    if check_center and not errs:
        # Verify the newly toggled gap submesh B (center quad) produced valid MV on seq 6
        grids = unpack_mv_grid(captured[6])
        for eye in range(2):
            hits = 0
            for y in range(36, 60):
                for x in range(42, 54):
                    qx, qy = grids[eye][y][x]
                    if qx == 0 and qy == 0 or (qx == INT16_MIN and qy == INT16_MIN):
                        continue
                    dx = (qx / 32767.0) * captured[6]["mv_max_abs"]
                    dy = (qy / 32767.0) * captured[6]["mv_max_abs"]
                    if abs(dx - (-0.20)) < 0.015 and abs(dy) < 0.015:
                        hits += 1
            if hits < 30:
                errs.append(f"seq 6 eye {eye}: gap submesh B center only {hits} matching pixels")
    return errs


def verify_shared_ib_two_vbs(captured: dict[int, dict]) -> list[str]:
    errs = []
    for seq in range(1, 4):
        if seq not in captured:
            return [f"missing frame seq {seq} (got {sorted(captured.keys())})"]
    if captured[1]["mv_draws"] != 0:
        errs.append(f"seq 1: expected 0 draws, got {captured[1]['mv_draws']}")
    f2 = captured[2]
    if f2["mv_draws"] != 4 or not (f2["flags"] & FLAG_HAS_RESIDUAL_MV):
        return [f"seq 2: expected 4 draws + MV flag, got draws={f2['mv_draws']} flags={f2['flags']:#x}"]
    grids = unpack_mv_grid(f2)
    for eye in range(2):
        left_ok = right_ok = 0
        for y in range(34, 62):
            for x in range(24, 42):
                qx, qy = grids[eye][y][x]
                if qx != 0 and qx != INT16_MIN:
                    dx = (qx / 32767.0) * f2["mv_max_abs"]
                    dy = (qy / 32767.0) * f2["mv_max_abs"]
                    if abs(dx - (-0.10)) < 0.015 and abs(dy) < 0.015:
                        left_ok += 1
            for x in range(54, 72):
                qx, qy = grids[eye][y][x]
                if qy != 0 and qy != INT16_MIN:
                    dx = (qx / 32767.0) * f2["mv_max_abs"]
                    dy = (qy / 32767.0) * f2["mv_max_abs"]
                    if abs(dx) < 0.015 and abs(dy - (+0.10)) < 0.015:
                        right_ok += 1
        if left_ok < 30 or right_ok < 30:
            errs.append(f"seq 2 eye {eye}: two-VB isolation failed (left_ok={left_ok}, right_ok={right_ok})")
    errs += check_mv_region(captured[3], 0.0, 0.0, expect_sentinel=True)
    return errs


def verify_outline(captured: dict[int, dict]) -> list[str]:
    errs = []
    for seq in range(1, 5):
        if seq not in captured:
            return [f"missing frame seq {seq}"]
    if captured[1]["mv_draws"] != 0 or captured[1]["mv_skipped"] != 4:
        errs.append(f"seq 1 (outline first frame): draws={captured[1]['mv_draws']} skipped={captured[1]['mv_skipped']}")
    # Main pass (passKind=0) + outline pass (passKind=1) x 2 eyes = 4 draws, NOT ambiguous!
    if captured[2]["mv_draws"] != 4 or captured[2]["mv_skipped"] != 0:
        errs.append(f"seq 2 (outline): expected draws=4 skipped=0, got draws={captured[2]['mv_draws']} skipped={captured[2]['mv_skipped']}")
    errs += check_mv_region(captured[2], +0.20, 0.00)
    errs += check_mv_region(captured[3], 0.00, +0.20)
    errs += check_mv_region(captured[4], 0.0, 0.0, expect_sentinel=True)
    return errs


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--dxvk", required=True)
    ap.add_argument("--probe", required=True)
    ap.add_argument("--work", required=True)
    ap.add_argument("--validate", action="store_true")
    ap.add_argument("--with-vrs", action="store_true", help="enable fixed-gaze VRS during MV capture")
    ap.add_argument("--packed-depth", action="store_true", help="use a combined D32/S8 scene target")
    ap.add_argument("--verbose", action="store_true")
    ap.add_argument("--draw-clear", action="store_true", help="test 0013 partial and fullscreen depth draws")
    ap.add_argument("--shared-camera", action="store_true", help="test 0012 camera isolation")
    ap.add_argument("--camera-globals", action="store_true", help="test 0011 VRChat camera diagnostics")
    ap.add_argument("--clone-history", action="store_true", help="test optional 0010 instance tracking")
    ap.add_argument("--buffer-reuse-only", action="store_true",
                    help="compare updates around submit and clear draws, plus IB alignment with --validate")
    args = ap.parse_args()

    cases = [
        ("absolute-1x", "basic", dict(capable=True), verify_basic),
        ("absolute-4x", "basic", dict(capable=True, samples=4, flip_y=True), verify_basic),
        ("walk-absolute", "walk", dict(capable=True), None),
        ("walk-residual", "walk", dict(capable=True, absolute=False), None),
        ("basic-1x-noflip",   "basic",           dict(samples=1, reversed_z=True,  flip_y=False, frames=35, sleep_ms=35, check_status=True), verify_basic),
        ("basic-4x-flip",     "basic",           dict(samples=4, reversed_z=True,  flip_y=True,  frames=9),  verify_basic),
        ("basic-stdz-fp16",   "basic",           dict(samples=1, reversed_z=False, flip_y=False, fp16=True, frames=9), verify_basic),
        ("basic-rowmajor",    "basic",           dict(samples=1, reversed_z=True,  flip_y=False, row_major=True, frames=9), verify_basic),
        ("basic-spi-2layer",  "basic",           dict(samples=1, reversed_z=True,  flip_y=True,  spi=True, frames=9), verify_basic),
        ("surface-shader-o3", "surface_o3",      dict(samples=1, reversed_z=True,  flip_y=False, frames=9), verify_basic),
        ("outline-pass-kind", "outline",         dict(samples=1, reversed_z=True,  flip_y=False, frames=7), verify_outline),
        ("mirror-pass-decoy", "mirror_decoy",    dict(samples=1, reversed_z=True,  flip_y=False, frames=9), verify_basic),
        ("outfit-toggle",     "toggle",          dict(samples=1, reversed_z=True,  flip_y=False, frames=9),  verify_toggle),
        ("blendshape-jump",   "blendshape_jump", dict(samples=1, reversed_z=True,  flip_y=False, frames=7),  verify_blendshape_jump),
        ("occlude-cutout",    "occlude_cutout",  dict(samples=1, reversed_z=True,  flip_y=True,  frames=5),  verify_occlude_cutout),
        ("clone-visible-walk", "clone_toggle", dict(capable=True, frames=9), verify_clone_toggle),
        ("ambiguous-clone",   "ambiguous",       dict(samples=1, reversed_z=True,  flip_y=False, frames=35, sleep_ms=35, check_status=True), None),
        ("dynamic-vbo-scan",  "dynamic_vbo",     dict(samples=1, reversed_z=True,  flip_y=False, frames=7),  verify_dynamic_vbo),
        ("dynvbo-gap-rescan", "dynvbo_gap",      dict(samples=1, reversed_z=True,  flip_y=False, frames=10, sleep_ms=130, check_status=True),
         lambda f: verify_dynvbo_rescan(f, 4, 6, check_center=True)),
        ("dynvbo-ib-rewrite", "dynvbo_ib_rewrite", dict(samples=1, reversed_z=True, flip_y=False, frames=10, sleep_ms=130, check_status=True),
         lambda f: verify_dynvbo_rescan(f, 2, 2)),
        ("two-vbs-same-ib",   "two_vbs_same_ib", dict(samples=1, reversed_z=True, flip_y=False, frames=7), verify_shared_ib_two_vbs),
        ("v2-server-compat",  "v2_compat",       dict(version=2, samples=1, reversed_z=True, flip_y=False, frames=7), None),
    ]

    if args.draw_clear:
        cases.extend((mode, mode, dict(capable=True, frames=36, check_status=True),
                      None if mode in ("clear_dense", "clear_explicit") else verify_basic)
                     for mode in ("clear_27", "clear_28", "clear_48", "clear_tail", "clear_full",
                                  "clear_viewport", "clear_scissor", "clear_instances",
                                  "clear_dense", "clear_explicit"))
    if args.shared_camera:
        with_status = ("shared_legacy", "shared_hint", "shared_conflict")
        cases.extend((mode, mode, dict(capable=True, frames=36 if mode in with_status else 9,
                                       check_status=mode in with_status),
                      None if mode == "shared_same" else verify_basic)
                     for mode in ("shared_legacy", "shared_hint", "shared_first", "shared_rotation",
                                  "shared_same", "shared_toggle", "shared_preclear", "shared_conflict"))
    if args.camera_globals:
        cases.extend((mode, mode, dict(frames=38, check_status=True), verify_basic)
                     for mode in ("camera_globals", "camera_partial", "camera_mixed"))
    if args.clone_history:
        opts = dict(capable=True, frames=9, clone_history=True)
        cases.extend([
            ("clone-history", "clone_toggle", opts, verify_clone_history),
            ("clone-reverse-order", "clone_reverse", opts, verify_clone_history),
            ("clone-one-eye", "clone_one_eye", opts, verify_clone_one_eye),
            ("clone-near", "clone_near", opts, verify_clone_toggle),
            ("clone-survivor", "clone_survives", opts, lambda f: verify_clone_history(f, True)),
            ("clone-no-history", "ambiguous", opts, lambda f: verify_ambiguous(f, Path(args.work) / "clone-no-history")),
        ])

    if args.buffer_reuse_only:
        cases = [
            (f"{mode}-{reuse}", mode,
             dict(capable=True, frames=9, sleep_ms=150, check_status=True, reuse=reuse), verify_basic)
            for mode in ("basic", "clear_full")
            for reuse in ("none", "vb", "ib", "vb_after", "ib_after")
            if mode == "clear_full" or not reuse.endswith("_after")
        ]
        if args.validate:
            tail = dict(capable=True, frames=9, sleep_ms=150, check_status=True, reuse="ib_tail")
            cases.append(("ib-tail-no-mv", "basic", dict(**tail, enable_mv=False), None))
            cases.append(("ib-tail", "basic", tail, verify_basic))
        cases.extend([
            ("dynvbo-gap", "dynvbo_gap", dict(capable=True, frames=9, sleep_ms=150, check_status=True),
             lambda f: verify_dynvbo_rescan(f, 4, 6, check_center=True)),
            ("dynvbo-ib-rewrite", "dynvbo_ib_rewrite", dict(capable=True, frames=9, sleep_ms=150, check_status=True),
             lambda f: verify_dynvbo_rescan(f, 2, 2)),
            ("two-vbs-same-ib", "two_vbs_same_ib", dict(capable=True, frames=9, sleep_ms=150, check_status=True),
             verify_shared_ib_two_vbs),
        ])

    all_ok = True
    for name, mode, kwargs, verifier in cases:
        captured, errs, work = run_probe_case(args, name, mode, **kwargs)
        if args.buffer_reuse_only:
            payloads = [(f["mv_draws"], f["mv_payload_bytes"]) for _, f in sorted(captured.items())]
            print(f"{name} (draws, bytes) = {payloads}")
            if sorted(captured) != list(range(1, kwargs["frames"] + 1)):
                errs.append("incomplete buffer reuse sequence")
            if name == "ib-tail-no-mv" and any(draws or size for draws, size in payloads):
                errs.append("unexpected replay with MV disabled")
        if not errs:
            if name == "ambiguous-clone":
                errs += verify_ambiguous(captured, work)
            elif name == "v2-server-compat":
                if len(captured) < 5:
                    errs.append(f"v2 compat only published {len(captured)} frames")
            elif verifier is not None:
                errs += verifier(captured)

        status = "PASS" if not errs else "FAIL"
        print(f"{status} {name}: {len(captured)} frames")
        for e in errs:
            print(f"     {e}")
        if errs:
            all_ok = False
            if args.verbose:
                for p in sorted(work.glob("*.log")):
                    print(f"--- {p.name} ---")
                    print(p.read_text(errors="replace")[-2500:])
                st = work / "wivrn_ext_depth.status"
                if st.exists():
                    print("--- .status ---")
                    print(st.read_text(errors="replace"))

    print("ALL AVATAR MV E2E PASSED" if all_ok else "SOME AVATAR MV E2E FAILED")
    return 0 if all_ok else 1


if __name__ == "__main__":
    sys.exit(main())
