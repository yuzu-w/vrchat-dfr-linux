# Depth export for WiVRn Application SpaceWarp

Patches `0003` and `0004` in `patches/dxvk` make DXVK send VRChat's scene
depth to the WiVRn server. WiVRn compresses it and streams it next to the video,
and the headset uses it for `XR_FB_space_warp` (half-rate rendering with
motion-vector frame synthesis). VRChat does not submit an OpenXR depth layer,
so DXVK is the only place where this depth can be read.

The receiving side is WiVRn's `external-depth` receiver
(`server/driver/external_depth.{h,cpp}` in the WiVRn repository, design in
`docs/spacewarp/03-stage3-dxvk-ipc-design.md` there). Everything here is off
unless `DXVK_WIVRN_DEPTH=1`; without it no depth code runs and depth buffers are
created as before.

## Data path

1. **Pass selection** (`DxvkContext::renderPassBindFramebuffer`). A render
   pass is a candidate if colour target 0 has the configured format (default
   `VK_FORMAT_R16G16B16A16_SFLOAT`, the same `fmt=97` scene pass that gaze VRS
   uses), it has a depth attachment, and it is at least `MIN_WIDTH` wide and
   either side-by-side (one layer, wider than tall) or two layers. The largest
   candidate seen since the last capture wins, and among equal sizes the latest
   one. The main camera renders after mirrors, so this is the main view.
   The depth clear value of the pass decides reversed or standard Z.
2. **Trigger** (`D3D11VkInterop::FlushRenderingCommands`). Proton's vrclient
   calls this on every `IVRCompositor::Submit`, once per eye, before handing
   the eye texture to the runtime. The patch queues a capture on the CS thread
   there. The second eye's flush finds no new candidate and does nothing, so
   each frame is captured once.
3. **GPU work** (`DxvkContext::wivrnDepthSubmit`, `dxvk_wivrn_depth*.comp`).
   One compute dispatch reads the depth buffer (single sample or MSAA). For
   each output pixel it takes up to 4x4 taps over the pixel's footprint, keeps
   the closest sample (across MSAA samples too), converts it to linear metres
   with the configured near/far planes, encodes it as
   `log2(z / near) / log2(far / near)` in `precision` bits and writes it into a
   host-visible buffer. The output size and precision come from the WiVRn
   server through the shared memory file (default 384x384 per eye, 12 bit).
   Output row 0 is the top of the eye. VRChat's scene pass is stored bottom-up,
   hence `FLIP_Y=1` by default.
4. **Publish** (worker thread `dxvk-wivrn-depth`). The worker waits, without
   blocking the game, until the command list that wrote the buffer has
   completed, copies it into the next slot of the `WVD1` ring under the slot's
   seqlock, commits `latest_frame_seq`, and sends the 24-byte `WVDP` ping to
   `127.0.0.1:9022` through `ws2_32` loaded at run time. The ping gives WiVRn a
   `CLOCK_MONOTONIC` arrival time, since Wine's clock cannot be compared with
   it. Three readback slots let up to three frames be in flight. A frame whose
   GPU work takes longer than 100 ms is dropped.

The depth buffer must be sampleable, so with `DXVK_WIVRN_DEPTH=1` every D3D11
depth-stencil texture gets `VK_IMAGE_USAGE_SAMPLED_BIT`.

## Settings

All are read once at start-up.

| Variable | Default | Purpose |
|---|---|---|
| `DXVK_WIVRN_DEPTH=1` | off | Master switch |
| `DXVK_WIVRN_DEPTH_FILE` | `/dev/shm/wivrn_ext_depth` | Shared memory file, Linux or Wine path. Must match `external-depth.shm-path` in WiVRn's `config.json` |
| `DXVK_WIVRN_DEPTH_UDP_PORT` | `9022` | Ping port, `0` = no ping. Must match `external-depth.udp-port` |
| `DXVK_WIVRN_DEPTH_FMT` | `97` | VkFormat of the scene pass colour target, `0` = any |
| `DXVK_WIVRN_DEPTH_MIN_WIDTH` | `1024` | Smallest pass width considered |
| `DXVK_WIVRN_DEPTH_FLIP_Y` | `1` | Source is stored bottom-up (VRChat) |
| `DXVK_WIVRN_DEPTH_SWAP_EYES` | `0` | Swap left and right |
| `DXVK_WIVRN_DEPTH_REVERSED` | `-1` | `-1` = from the depth clear value, `1` = reversed Z, `0` = standard Z |
| `DXVK_WIVRN_DEPTH_NEAR` / `_FAR` | `0.001` / `1000` | Camera clip planes in metres, used to linearize depth. The default near plane matches VRChat's graphics option that forces the near clip to 1 mm |
| `DXVK_WIVRN_DEPTH_FILTER` | `min` | `nearest` takes one tap per output pixel instead of the closest of up to 4x4 |
| `DXVK_WIVRN_DEPTH_LOG=1` | off | Log every 5 s: captured, published, latency from recording to publish, drops |

On the WiVRn side, enable the receiver in `~/.config/wivrn/config.json`:

```json
"external-depth": { "enabled": true }
```

turn on Application SpaceWarp in the headset's WiVRn settings, and turn on
VRChat's graphics option that forces the near clip plane to 1 mm, so that the
default `DXVK_WIVRN_DEPTH_NEAR=0.001` is right in every world. With both
gaze VRS and depth export, the launch options look like:

    DXVK_GAZE_VRS=1 DXVK_GAZE_CONFIG=/home/you/.config/vrchat-dfr/dfr.conf DXVK_WIVRN_DEPTH=1 %command%

## Known limits

- **Near/far are not detected.** They are fixed by `DXVK_WIVRN_DEPTH_NEAR` and
  `_FAR`. Without VRChat's forced 1 mm near clip, worlds set their own near
  plane, and a wrong near plane scales all depths by the same factor, which
  mostly affects reprojection during head translation, not rotation. The far
  plane hardly matters when it is much larger than the near plane. Detection
  (e.g. reading `_ProjectionParams` from Unity's constant buffers) is not
  planned for now.
- Capturing at the submit assumes nothing reuses the scene depth buffer
  between the last scene pass and the VR submit. VRChat's post-processing does
  not write depth, but this needs checking in game.
- Only depth is exported. WiVRn derives motion vectors from depth and head
  motion, so moving avatars are not compensated.
- The flip and eye order defaults come from the gaze VRS settings that work
  in VRChat, not from a depth test in the headset.

## Tests

`bash scripts/test-wivrn-depth-e2e.sh` builds `tests/e2e/d3d11_depth_probe.cpp`,
runs it under Wine with the built DLLs, and plays the WiVRn server in
`tests/e2e/test_wivrn_depth_e2e.py`: it creates the shared memory file, asks
for 64x48 at 12 bit, listens for pings, and checks the published depth against
the probe's scene (10 m, with a 1 m rectangle in a different quarter of each
eye) for 1x and 4x MSAA, reversed and standard Z, with and without the Y flip.
It also checks that two flushes per frame give one depth frame and one ping.
`--with-vrs` turns gaze VRS on as well, `--validate` adds the Khronos
validation layer.
