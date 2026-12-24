#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""End-to-end test of the WiVRn depth & camera pose export in patched DXVK DLLs.

Plays the WiVRn server's side of the WVD1 v2 / WVDP protocol (see
dxvk_wivrn_depth_shm.h): creates the shared memory file, asks for a depth size
and precision, listens for the UDP ping, and checks both the rendered depth and
the exported stereo World-to-View camera poses / auto-detected clip planes.
"""

from __future__ import annotations

import argparse
import ctypes
import math
import mmap
import os
import socket
import struct
import subprocess
import sys
import time
from pathlib import Path

SHM_MAGIC = 0x31445657
SHM_VERSION = 2
NUM_SLOTS = 4
MAX_PIXELS = 512 * 512 * 2
SLOT_HDR_SIZE = 192
SLOT_STRIDE = SLOT_HDR_SIZE + MAX_PIXELS * 2
SLOTS_OFFSET = 128
SHM_SIZE = SLOTS_OFFSET + NUM_SLOTS * SLOT_STRIDE
UDP_MAGIC = 0x50445657

SERVER_CTRL_FMT = "<IIIIHHBBBBQqIIq2I"
SLOT_HDR_FMT = "<IIQqQHHBBH2f2fII24fIf2f2f2I"
assert struct.calcsize(SLOT_HDR_FMT) == SLOT_HDR_SIZE
UDP_FMT = "<IHHQq"

FLAG_VALID = 1 << 0
FLAG_REVERSED = 1 << 1
FLAG_INFINITE_FAR = 1 << 2
SLOT_FLAG_APP_DISPLAY_TIME = 1 << 5
FLAG_CAMERA_POSE = 1 << 6
FLAG_DETECTED_CLIP_Z = 1 << 7

POSE_FLAG_VERIFIED_BY_VP = 1 << 0
POSE_FLAG_LEFT_HANDED_WORLD = 1 << 1
POSE_FLAG_OBLIQUE_PROJ = 1 << 3

APP_T0 = 7_000_000_000_000
NEAR_M, FAR_M = 1.0, 10.0


class Server:
    def __init__(self, path: Path, width: int, height: int, precision: int, port: int):
        self.path = path
        with open(path, "wb") as f:
            f.truncate(SHM_SIZE)
        self.fd = os.open(path, os.O_RDWR)
        self.mm = mmap.mmap(self.fd, SHM_SIZE)
        struct.pack_into(SERVER_CTRL_FMT, self.mm, 0, SHM_MAGIC, SHM_VERSION, SHM_SIZE, 1,
                         width, height, 1, precision, 2, 0, 1, 0, os.getpid(), 0, 0, 0, 0)
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.sock.bind(("127.0.0.1", port))
        self.sock.setblocking(False)
        self.pings: list[tuple[int, int]] = []

    def set_frame(self, frame_id: int) -> None:
        # pack_into clears its destination before writing. Use aligned stores
        # like the real producer on the x86-64 Wine test host.
        ctypes.c_int64.from_buffer(self.mm, 48).value = app_time(frame_id)
        ctypes.c_uint64.from_buffer(self.mm, 24).value = frame_id

    def drain_pings(self) -> None:
        while True:
            try:
                data = self.sock.recv(64)
            except BlockingIOError:
                return
            if len(data) == 24:
                magic, version, slot, seq, _ = struct.unpack(UDP_FMT, data)
                if magic == UDP_MAGIC and version == 1:
                    self.pings.append((slot, seq))

    def latest(self):
        """Returns (seq, header tuple, pixels) of the newest stable slot, or None."""
        seq = struct.unpack_from("<Q", self.mm, 64 + 16)[0]
        if seq == 0:
            return None
        off = SLOTS_OFFSET + (seq % NUM_SLOTS) * SLOT_STRIDE
        s1 = struct.unpack_from("<I", self.mm, off)[0]
        if s1 & 1:
            return None
        hdr = struct.unpack_from(SLOT_HDR_FMT, self.mm, off)
        w, h, payload = hdr[5], hdr[6], hdr[14]
        pixels = bytes(self.mm[off + SLOT_HDR_SIZE: off + SLOT_HDR_SIZE + payload])
        s2 = struct.unpack_from("<I", self.mm, off)[0]
        if s1 != s2 or hdr[2] != seq:
            return None
        return seq, hdr, pixels

    def close(self) -> None:
        struct.pack_into("<I", self.mm, 12, 0)
        self.mm.close()
        os.close(self.fd)
        self.sock.close()


def app_time(frame_id: int) -> int:
    return APP_T0 + frame_id * 1000


def decode(code: int, qmax: int, near: float, far: float) -> float:
    return near * (far / near) ** (code / qmax)


def det3(m) -> float:
    return (
        m[0] * (m[5] * m[10] - m[6] * m[9])
        - m[1] * (m[4] * m[10] - m[6] * m[8])
        + m[2] * (m[4] * m[9] - m[5] * m[8])
    )


def eye_pos(m) -> tuple[float, float, float]:
    return (
        -(m[0] * m[3] + m[4] * m[7] + m[8] * m[11]),
        -(m[1] * m[3] + m[5] * m[7] + m[9] * m[11]),
        -(m[2] * m[3] + m[6] * m[7] + m[10] * m[11]),
    )


def mul3x4_inv(cur, prev):
    # inv(prev) = [R^T | -R^T * t]
    pR_t = [prev[0], prev[4], prev[8], prev[1], prev[5], prev[9], prev[2], prev[6], prev[10]]
    pt = [
        -(pR_t[0] * prev[3] + pR_t[1] * prev[7] + pR_t[2] * prev[11]),
        -(pR_t[3] * prev[3] + pR_t[4] * prev[7] + pR_t[5] * prev[11]),
        -(pR_t[6] * prev[3] + pR_t[7] * prev[7] + pR_t[8] * prev[11]),
    ]
    out = [0.0] * 12
    for r in range(3):
        for c in range(3):
            out[r * 4 + c] = (
                cur[r * 4 + 0] * pR_t[0 * 3 + c]
                + cur[r * 4 + 1] * pR_t[1 * 3 + c]
                + cur[r * 4 + 2] * pR_t[2 * 3 + c]
            )
        out[r * 4 + 3] = (
            cur[r * 4 + 0] * pt[0]
            + cur[r * 4 + 1] * pt[1]
            + cur[r * 4 + 2] * pt[2]
            + cur[r * 4 + 3]
        )
    return out


def f32(x: float) -> float:
    return struct.unpack("<f", struct.pack("<f", x))[0]


def expected_recovered_far(proj_near: float, proj_far: float, reversed_z: bool) -> float:
    """Accounts for IEEE-754 float32 quantization of P22 when far/near is huge in standard Z."""
    n, f = f32(proj_near), f32(proj_far)
    denom = f32(f - n)
    if reversed_z:
        c0 = f32(-n / denom)
        c1 = f32(f32(n * f) / denom)
        return -c1 / c0
    c0 = f32(f / denom)
    c1 = f32(-f32(n * f) / denom)
    return -c1 / (c0 - 1.0)


def check_pose(hdr, proj_near: float, proj_far: float, reversed_z: bool, inf_far: bool,
               env_near: float | None, env_far: float | None) -> list[str]:
    errors = []
    flags = hdr[1]
    n0, n1, f0, f1 = hdr[10], hdr[11], hdr[12], hdr[13]
    vm0 = hdr[16:28]
    vm1 = hdr[28:40]
    pose_flags = hdr[40]
    ipd = hdr[41]
    dn0, dn1 = hdr[42], hdr[43]
    df0, df1 = hdr[44], hdr[45]

    if not flags & FLAG_CAMERA_POSE:
        errors.append("FLAG_CAMERA_POSE missing")
        return errors
    if not flags & FLAG_DETECTED_CLIP_Z:
        errors.append("FLAG_DETECTED_CLIP_Z missing")
    if not pose_flags & POSE_FLAG_VERIFIED_BY_VP:
        errors.append(f"PoseFlagVerifiedByVP missing (pose_flags=0x{pose_flags:x})")
    if not pose_flags & POSE_FLAG_LEFT_HANDED_WORLD:
        errors.append(f"PoseFlagLeftHandedWorld missing (pose_flags=0x{pose_flags:x})")
    if pose_flags & POSE_FLAG_OBLIQUE_PROJ:
        errors.append(f"Captured oblique mirror pass (pose_flags=0x{pose_flags:x})")
    if abs(ipd - 0.064) > 1e-3:
        errors.append(f"ipdWorld {ipd:.5f}, expected 0.064")
    if abs(abs(det3(vm0)) - 1.0) > 2e-3 or abs(abs(det3(vm1)) - 1.0) > 2e-3:
        errors.append(f"non-orthonormal viewMatrix det=({det3(vm0):.4f},{det3(vm1):.4f})")

    # Must match the main camera (y ≈ 1.65, |x| < 1), not the shadow (-100,80,100) or mirror (50,2,-50)
    p0 = eye_pos(vm0)
    if abs(p0[0]) > 2.0 or abs(p0[1] - 1.65) > 0.1 or p0[2] < -0.5:
        errors.append(f"eye0_pos {p0} does not match main camera trajectory")

    # Detected clip planes from P
    if abs(dn0 - proj_near) > max(1e-4, proj_near * 0.02) or abs(dn1 - proj_near) > max(1e-4, proj_near * 0.02):
        errors.append(f"detectedNearZ ({dn0},{dn1}), expected {proj_near}")
    exp_det_far = expected_recovered_far(proj_near, proj_far, reversed_z) if not inf_far else 0.0
    if inf_far:
        if df0 != 0.0 or df1 != 0.0:
            errors.append(f"detectedFarZ ({df0},{df1}), expected 0 for infinite far")
        if env_far is None and not (flags & FLAG_INFINITE_FAR):
            errors.append("FLAG_INFINITE_FAR missing")
    else:
        if abs(df0 - exp_det_far) > max(0.5, exp_det_far * 0.02) or abs(df1 - exp_det_far) > max(0.5, exp_det_far * 0.02):
            errors.append(f"detectedFarZ ({df0},{df1}), expected {exp_det_far:.3f} (nom {proj_far})")
        if flags & FLAG_INFINITE_FAR:
            errors.append("unexpected FLAG_INFINITE_FAR on finite far")

    # Effective SlotHeader near/far (env override wins over auto-detection)
    exp_n = env_near if env_near is not None else proj_near
    if abs(n0 - exp_n) > max(1e-4, exp_n * 0.02):
        errors.append(f"nearZ[0] {n0}, expected {exp_n}")
    if env_far is not None:
        if abs(f0 - env_far) > max(0.5, env_far * 0.02):
            errors.append(f"farZ[0] {f0}, expected env override {env_far}")
    elif inf_far:
        if not (math.isfinite(f0) and f0 >= max(1000.0, exp_n * 1000.0) * 0.99):
            errors.append(f"farZ[0] {f0}, expected finite cap for infinite far")
    else:
        if abs(f0 - exp_det_far) > max(0.5, exp_det_far * 0.02):
            errors.append(f"farZ[0] {f0}, expected auto {exp_det_far:.3f}")

    return errors


def check_frame(hdr, pixels: bytes, flip_y: bool, reversed_z: bool) -> list[str]:
    _, flags, _, _, _, w, h, fmt, prec, _, n0, n1, f0, f1, payload = hdr[:15]
    errors = []
    if fmt != 1:
        errors.append(f"format {fmt}, expected 1 (log depth)")
    if not flags & FLAG_VALID:
        errors.append("valid flag missing")
    if bool(flags & FLAG_REVERSED) != reversed_z:
        errors.append(f"reversed flag {bool(flags & FLAG_REVERSED)}, expected {reversed_z}")
    if payload != w * h * 4:
        errors.append(f"payload {payload} B for {w}x{h}")
        return errors
    qmax = (1 << prec) - 1
    codes = struct.unpack(f"<{w * h * 2}H", pixels)
    wrong = 0
    for eye in range(2):
        for y in range(h):
            top = (y < h // 2) != flip_y
            for x in range(w):
                left = x < w // 2
                near_here = top and (left if eye == 0 else not left)
                if abs(y - h // 2) <= 1 or abs(x - w // 2) <= 1:
                    continue
                z = decode(codes[eye * w * h + y * w + x], qmax, n0, f0)
                expected = NEAR_M if near_here else FAR_M
                if abs(z - expected) > expected * 0.03:
                    if wrong < 5:
                        errors.append(f"eye {eye} ({x},{y}): {z:.3f} m, expected {expected} m (n={n0}, f={f0})")
                    wrong += 1
    if wrong:
        errors.append(f"{wrong} pixels wrong in total")
    return errors


def run_case(args, name: str, samples: int, reversed_z: bool, flip_y: bool,
             proj_near: float = 0.001, proj_far: float = 1000.0,
             inf_far: bool = False, pre_clear: bool = False,
             env_near: float | None = None, env_far: float | None = None,
             mirror_mode: str = "small") -> bool:
    work = Path(args.work) / name
    work.mkdir(parents=True, exist_ok=True)
    shm = work / "wivrn_ext_depth"
    port = 29022
    server = Server(shm, 64, 48, 12, port)
    env = {k: v for k, v in os.environ.items() if not k.startswith("DXVK_")}
    env.update(
        WINEDEBUG="-all", WINEDLLOVERRIDES="d3d11,dxgi=n;mscoree,mshtml=",
        DXVK_LOG_LEVEL="info", DXVK_LOG_PATH=str(work),
        DXVK_WIVRN_DEPTH="1", DXVK_WIVRN_DEPTH_LOG="1",
        DXVK_WIVRN_DEPTH_FILE=str(shm),
        DXVK_WIVRN_DEPTH_UDP_PORT=str(port),
        DXVK_WIVRN_DEPTH_FLIP_Y="1" if flip_y else "0",
    )
    if env_near is not None:
        env["DXVK_WIVRN_DEPTH_NEAR"] = str(env_near)
    if env_far is not None:
        env["DXVK_WIVRN_DEPTH_FAR"] = str(env_far)
    if args.with_vrs:
        env.update(DXVK_GAZE_VRS="1", DXVK_GAZE_FMT="97", DXVK_GAZE_FAKE="fixed")
    if args.validate:
        env.update(VK_INSTANCE_LAYERS="VK_LAYER_KHRONOS_validation",
                   VK_KHRONOS_VALIDATION_LOG_FILENAME=str(work / "validation.log"))
        (work / "validation.log").unlink(missing_ok=True)
    for dll in ("d3d11.dll", "dxgi.dll"):
        (work / dll).write_bytes((Path(args.dxvk) / dll).read_bytes())
    probe = work / "probe.exe"
    probe.write_bytes(Path(args.probe).read_bytes())
    out_path = work / "probe.out"
    out_file = open(out_path, "wb")
    proc = subprocess.Popen(
        ["wine", str(probe), "2048", "1152", str(args.seconds), str(samples),
         "1" if reversed_z else "0", str(NEAR_M), str(FAR_M),
         str(proj_near), str(proj_far),
         "1" if inf_far else "0", "1" if pre_clear else "0", mirror_mode],
        cwd=work, env=env, stdout=out_file, stderr=subprocess.STDOUT)

    errors: list[str] = []
    frames = 0
    seen_seq = 0
    checked = None
    pose_errors: list[str] = []
    prev_vm0 = None
    moved_ok = False
    jumped = False
    deadline = time.monotonic() + args.seconds + 120
    frame_id = 1
    untagged = bad_tags = 0
    untagged_sample = None
    while proc.poll() is None and time.monotonic() < deadline:
        frame_id += 1
        server.set_frame(frame_id)
        server.drain_pings()
        latest = server.latest()
        if latest and latest[0] != seen_seq:
            seen_seq = latest[0]
            frames += 1
            hdr = latest[1]
            if not hdr[1] & SLOT_FLAG_APP_DISPLAY_TIME:
                untagged += 1
                if untagged_sample is None:
                    untagged_sample = (seen_seq, hex(hdr[1]), hdr[3], hdr[4], frame_id)
            elif hdr[3] - app_time(hdr[4]) not in (-1000, 0, 1000):
                bad_tags += 1
            if frames >= 5:
                pe = check_pose(hdr, proj_near, proj_far, reversed_z, inf_far, env_near, env_far)
                if pe and not pose_errors:
                    pose_errors = pe
                vm0 = hdr[16:28]
                if prev_vm0 is not None:
                    delta = mul3x4_inv(vm0, prev_vm0)
                    if abs(det3(delta) - 1.0) > 3e-3:
                        errors.append(f"V_cur * inv(V_prev) det={det3(delta):.4f}, expected +1")
                    dlen = math.sqrt(delta[3] ** 2 + delta[7] ** 2 + delta[11] ** 2)
                    if dlen > 3.0 and sum(delta[k] for k in (0, 5, 10)) < 1.6:
                        jumped = True
                    if dlen > 0.01:
                        moved_ok = True
                prev_vm0 = vm0
            # Secondary cameras start after warmup. Check pixels as well as
            # pose on subsequent frames, even if the first sample was good.
            if frames >= 5 and (checked is None or (not checked and mirror_mode != "small")):
                # When env overrides deliberately disagree with projection, skip pixel metre check
                if env_near is None and env_far is None:
                    checked = check_frame(hdr, latest[2], flip_y, reversed_z)
                else:
                    checked = []
        time.sleep(0.002)
    if proc.poll() is None:
        proc.kill()
    proc.wait(timeout=30)
    out_file.close()
    out = out_path.read_text(errors="replace")
    server.drain_pings()
    subprocess.run(["wineserver", "-k"], stderr=subprocess.DEVNULL)
    server.close()

    if proc.returncode != 0:
        errors.append(f"probe exited with {proc.returncode}: {out.strip()[-500:]}")
    if checked is None:
        errors.append(f"only {frames} depth frames published")
    else:
        errors += checked
    errors += pose_errors
    if frames >= 8 and not moved_ok:
        errors.append("camera pose did not advance across frames")
    probe_frames = int(out.split("after ")[1].split()[0]) if "after " in out else 0
    if probe_frames and frames > probe_frames + 2:
        errors.append(f"{frames} depth frames for {probe_frames} probe frames: flushes are not deduplicated")
    if mirror_mode == "teleport" and not jumped:
        errors.append("real camera teleport and snap turn did not propagate")
    if untagged:
        errors.append(f"{untagged} depth frames without the application display time (first={untagged_sample})")
    if bad_tags:
        errors.append(f"{bad_tags} depth frames echo a display time that does not match their server frame")
    if not server.pings:
        errors.append("no UDP ping received")
    elif server.pings[-1][1] < seen_seq:
        errors.append(f"last ping seq {server.pings[-1][1]} is behind published seq {seen_seq}")
    log = "".join(p.read_text(errors="replace") for p in work.glob("*.log"))
    if "WivrnDepth: first depth frame published" not in log:
        errors.append("DXVK log has no first-frame message")

    if args.validate:
        vlog = work / "validation.log"
        text = vlog.read_text(errors="replace") if vlog.exists() else ""
        vuids = sorted({line.split("VUID")[1].split()[0] if "VUID" in line else line[:80]
                        for line in text.splitlines() if "Validation Error" in line})
        if vuids:
            errors.append(f"validation errors: {', '.join('VUID' + v for v in vuids[:8])}")

    status = "PASS" if not errors else "FAIL"
    print(f"{status} {name}: {frames} depth frames, {probe_frames} probe frames, {len(server.pings)} pings")
    for e in errors:
        print(f"     {e}")
    if errors and args.verbose:
        print(log[-3000:])
    return not errors


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--dxvk", required=True)
    ap.add_argument("--probe", required=True)
    ap.add_argument("--work", required=True)
    ap.add_argument("--seconds", type=float, default=4.0)
    ap.add_argument("--verbose", action="store_true")
    ap.add_argument("--with-vrs", action="store_true", help="also enable gaze VRS on the scene pass")
    ap.add_argument("--validate", action="store_true", help="run under the Khronos validation layer")
    args = ap.parse_args()

    cases = [
        ("reversed-1x-noflip",     1, True,  False, 0.001, 1000.0, False, False, None, None),
        ("reversed-4x-noflip",     4, True,  False, 0.001, 1000.0, False, False, None, None),
        ("standard-1x-noflip",     1, False, False, 0.001, 1000.0, False, False, None, None),
        ("reversed-4x-flip",       4, True,  True,  0.001, 1000.0, False, False, None, None),
        ("auto-clip-0.05-250",     1, True,  False, 0.05,  250.0,  False, False, None, None),
        ("reversed-inf-far",       1, True,  False, 0.05,  1000.0, True,  False, None, None),
        ("pre-clear-fallback",     1, True,  False, 0.05,  250.0,  False, True,  None, None),
        ("mirror-large-first",     1, True,  False, 0.05,  250.0,  False, False, None, None, "large"),
        ("mirror-heavy-first",     1, True,  False, 0.05,  250.0,  False, False, None, None, "heavy"),
        ("mirror-after-main",      1, True,  False, 0.05,  250.0,  False, False, None, None, "after"),
        ("mirror-after-pre-clear", 1, True,  False, 0.05,  250.0,  False, True,  None, None, "after"),
        ("shared-depth-read-only", 1, True,  False, 0.05,  250.0,  False, False, None, None, "overlay"),
        ("shared-depth-detail",    1, True,  False, 0.05,  250.0,  False, True,  None, None, "detail"),
        ("secondary-late",         1, True,  False, 0.05,  250.0,  False, False, None, None, "secondary"),
        ("secondary-after-clear",  1, True,  False, 0.05,  250.0,  False, True,  None, None, "secondary"),
        ("secondary-heavy-first",  1, True,  False, 0.05,  250.0,  False, False, None, None, "secondary_first"),
        ("no-pose-after-clear",    1, True,  False, 0.05,  250.0,  False, True,  None, None, "no_pose"),
        ("real-camera-teleport",   1, True,  False, 0.05,  250.0,  False, False, None, None, "teleport"),
        ("env-clip-override",      1, True,  False, 0.05,  250.0,  False, False, 0.01, 500.0),
    ]
    ok = all([run_case(args, *c) for c in cases])
    print("ALL PASSED" if ok else "SOME FAILED")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
