#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""End-to-end test of the WiVRn depth export in the patched DXVK DLLs.

Plays the WiVRn server's side of the WVD1/WVDP protocol (see WiVRn's
server/driver/external_depth.h): creates the shared memory file, asks for a
depth size and precision, listens for the UDP ping, and checks the depth that
tests/e2e/d3d11_depth_probe.cpp renders: 10 m everywhere, 1 m in the top-left
quarter of the left eye and the top-right quarter of the right eye.
"""

from __future__ import annotations

import argparse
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
SHM_VERSION = 1
NUM_SLOTS = 4
MAX_PIXELS = 512 * 512 * 2
SLOT_STRIDE = 64 + MAX_PIXELS * 2
SLOTS_OFFSET = 128
SHM_SIZE = SLOTS_OFFSET + NUM_SLOTS * SLOT_STRIDE
UDP_MAGIC = 0x50445657

SERVER_CTRL_FMT = "<IIIIHHBBBBQqIIq2I"
SLOT_FLAG_APP_DISPLAY_TIME = 1 << 5
APP_T0 = 7_000_000_000_000
SLOT_HDR_FMT = "<IIQqQHHBBH2f2fII"
UDP_FMT = "<IHHQq"

FLAG_VALID = 1 << 0
FLAG_REVERSED = 1 << 1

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
        # Application display time, echoed by the producer (slot_flag_app_display_time)
        struct.pack_into("<q", self.mm, 48, app_time(frame_id))
        struct.pack_into("<Q", self.mm, 24, frame_id)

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
        pixels = bytes(self.mm[off + 64: off + 64 + payload])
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


def check_frame(hdr, pixels: bytes, flip_y: bool, reversed_z: bool) -> list[str]:
    _, flags, _, _, _, w, h, fmt, prec, _, n0, n1, f0, f1, payload, _ = hdr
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
            # Output row 0 is the top of the eye. With FLIP_Y the source is
            # read bottom-up, so the probe's top quarter lands at the bottom.
            top = (y < h // 2) != flip_y
            for x in range(w):
                left = x < w // 2
                near_here = top and (left if eye == 0 else not left)
                # Skip the pixels on the rectangle's edges, where the min filter
                # legitimately picks the nearer depth
                if abs(y - h // 2) <= 1 or abs(x - w // 2) <= 1:
                    continue
                z = decode(codes[eye * w * h + y * w + x], qmax, n0, f0)
                expected = NEAR_M if near_here else FAR_M
                if abs(z - expected) > expected * 0.02:
                    if wrong < 5:
                        errors.append(f"eye {eye} ({x},{y}): {z:.3f} m, expected {expected} m")
                    wrong += 1
    if wrong:
        errors.append(f"{wrong} pixels wrong in total")
    return errors


def run_case(args, name: str, samples: int, reversed_z: bool, flip_y: bool) -> bool:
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
        DXVK_WIVRN_DEPTH_FILE=str(shm),  # Linux path: the patch maps it to Z:
        DXVK_WIVRN_DEPTH_UDP_PORT=str(port),
        DXVK_WIVRN_DEPTH_FLIP_Y="1" if flip_y else "0",
    )
    if args.with_vrs:
        # Gaze VRS on the same pass, with a fixed fake gaze instead of a bridge
        env.update(DXVK_GAZE_VRS="1", DXVK_GAZE_FMT="97", DXVK_GAZE_FAKE="fixed")
    if args.validate:
        env.update(VK_INSTANCE_LAYERS="VK_LAYER_KHRONOS_validation",
                   VK_KHRONOS_VALIDATION_LOG_FILENAME=str(work / "validation.log"))
        (work / "validation.log").unlink(missing_ok=True)
    for dll in ("d3d11.dll", "dxgi.dll"):
        (work / dll).write_bytes((Path(args.dxvk) / dll).read_bytes())
    probe = work / "probe.exe"
    probe.write_bytes(Path(args.probe).read_bytes())
    # DXVK also logs to stdout: an unread pipe would fill up and stall the probe
    out_path = work / "probe.out"
    out_file = open(out_path, "wb")
    proc = subprocess.Popen(
        ["wine", str(probe), "2048", "1152", str(args.seconds), str(samples),
         "1" if reversed_z else "0", str(NEAR_M), str(FAR_M)],
        cwd=work, env=env, stdout=out_file, stderr=subprocess.STDOUT)

    errors: list[str] = []
    frames = 0
    seen_seq = 0
    checked = None
    # Wine can take a while to start in a fresh prefix
    deadline = time.monotonic() + args.seconds + 120
    frame_id = 1
    untagged = bad_tags = 0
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
            elif hdr[3] - app_time(hdr[4]) not in (-1000, 0, 1000):
                bad_tags += 1
            if checked is None and frames >= 5:
                checked = check_frame(latest[1], latest[2], flip_y, reversed_z)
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
    probe_frames = int(out.split("after ")[1].split()[0]) if "after " in out else 0
    # Two flushes per probe frame must give one depth frame
    if probe_frames and frames > probe_frames + 2:
        errors.append(f"{frames} depth frames for {probe_frames} probe frames: flushes are not deduplicated")
    if untagged:
        errors.append(f"{untagged} depth frames without the application display time")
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
        ("reversed-1x-noflip", 1, True, False),
        ("reversed-4x-noflip", 4, True, False),
        ("standard-1x-noflip", 1, False, False),
        ("reversed-4x-flip", 4, True, True),
    ]
    ok = all([run_case(args, *c) for c in cases])
    print("ALL PASSED" if ok else "SOME FAILED")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
