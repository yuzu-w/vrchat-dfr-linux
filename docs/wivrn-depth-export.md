# Depth and Avatar MV export for WiVRn Application SpaceWarp

Patches `0003` and `0004` in `patches/dxvk` make DXVK send VRChat's scene
depth and stereo camera pose to the WiVRn server (`WVD1` v2). Patches `0005`
and `0006` extend the ring to `WVD1` v3 (while falling back cleanly to v2
when `server.version == 2`) to also capture and export **VRChat Avatar dynamic
motion vectors** for tagged avatar shaders. Patch `0007` reads bit 0 of
`ServerControl::mvCapabilities` (offset 56) and advertises absolute XY in
`SlotHeader::mvFlags` bit 0 (offset 184) only for a nonempty absolute payload.
Legacy servers leave the capability at zero and receive residuals. WiVRn
compresses the depth and avatar MV and streams them next to the video, and
the headset uses them for `XR_FB_space_warp` (half-rate rendering with
motion-vector frame synthesis). VRChat does not submit an OpenXR depth or
motion-vector layer, so DXVK is the only place where they can be captured.

The receiving side is WiVRn's `external-depth` receiver
(`server/driver/external_depth.{h,cpp}` in the WiVRn repository, design in
`docs/spacewarp/03-stage3-dxvk-ipc-design.md` there). Everything here is off
unless `DXVK_WIVRN_DEPTH=1`; without it no depth or avatar MV code runs and
buffers/depth textures are created as before.

## Data path

1. **Pass selection & VS CB pose tracking** (`DxvkContext::renderPassBindFramebuffer`,
   `DxvkContext::commitGraphicsState`, `DxvkContext::endCurrentPass`). A render
   pass is a candidate if colour target 0 has the configured format (default
   `VK_FORMAT_R16G16B16A16_SFLOAT`, the same `fmt=97` scene pass that gaze VRS
   uses), it has a depth attachment, it is at least `MIN_WIDTH` wide, it is
   either side-by-side (one layer, wider than tall) or two layers, and it wrote
   depth. Patch 0008 excludes detected oblique projections before ranking
   live or pre-clear candidates. Larger targets have priority. Patch 0009
   ranks verified normal views sharing an uncleared depth image by each
   pass's own tested depth writes. A read-only overlay cannot replace a
   verified writer. Across equal-size captures a verified view takes priority
   over an unverified one. For two competing verified views DXVK can use
   the previous submitted position to break a tie. One view must be closer
   than 6 virtual IPDs and the other farther than 20. This requires matching
   dimensions, an IPD change within 5% and history at most 100 ms old.
   Rotation alone cannot trigger this rule. Only current-frame candidates
   qualify. Different images otherwise use the original quarter-write
   threshold at equal area. Explicit `DXVK_WIVRN_DEPTH_FORCE_PASS` bypasses
   automatic arbitration.
   With `DXVK_WIVRN_DEPTH_POSE=1` (default), depth-tested draws track reused
   Vertex Shader constant buffer slices on the CS thread (zero GPU readback,
   no hard-coded Unity offsets) to identify the stereo World-to-View matrices
   `viewMatrix[2][12]` (preferred via `P * V == VP`, falling back to stereo
   baseline geometry, cross-CB `P/V/VP`, or single-eye split viewports) and
   extract per-eye clip planes (`near_z` / `far_z` / infinite far).
   Before a candidate depth buffer is cleared or discarded (including Unity's
   fullscreen `ALWAYS`+write clear draw), DXVK runs a fallback pose scan if not
   yet locked, dispatches a pre-clear capture and stages it.
   Patch 0013 treats only simple direct triangle or quad draws with one or
   two instances as possible clears. The viewport and scissor must overlap
   an entire eye. Tagged avatar, geometry and tessellation shaders do not
   trigger capture. These checks cannot establish actual pixel coverage.
   When a guessed clear splits a verified view on the same depth image,
   a shorter tail with no matching avatar draws cannot displace a staged
   scene containing avatar draws. Explicit clears keep the original policy.
   The status counters `draw_clear_rejected` and `avatar_stage_kept` count
   rejected guesses and protected stage decisions over the context lifetime.
   Use differences between samples. Neither counter is a frame count.
2. **Trigger** (`D3D11VkInterop::FlushRenderingCommands`). Proton's vrclient
   calls this on every `IVRCompositor::Submit`, once per eye, before handing
   the eye texture to the runtime. The patch queues a capture on the CS thread
   there and commits the winning live or staged pre-clear capture. The second
   eye's flush finds no new candidate and does nothing, so each frame is
   captured once.
3. **GPU work** (`DxvkContext::wivrnDepthSubmit`, `dxvk_wivrn_depth*.comp`).
   One compute dispatch reads the depth buffer (single sample or MSAA). For
   each output pixel it takes up to 4x4 taps over the pixel's footprint, keeps
   the closest sample (across MSAA samples too), converts it to linear metres
   with the per-eye near/far planes (auto-detected from `P` unless overridden,
   supporting finite and infinite far in reversed and standard Z), encodes it as
   `log2(z / near) / log2(far / near)` in `precision` bits and writes it into a
   host-visible buffer. The output size and precision come from the WiVRn
   server through the shared memory file (default 384x384 per eye, 12 bit).
   Output row 0 is the top of the eye. VRChat's scene pass is stored bottom-up,
   hence `FLIP_Y=1` by default.
4. **Avatar Residual MV capture & replay** (`DxvkContext::wivrnAvatarMvRecordDraws`,
   `DxvkWivrnAvatarMv`, `dxvk_wivrn_mv_*.{comp,vert,frag}`). When
   `DXVK_WIVRN_AVATAR_MV=1` (default when `DXVK_WIVRN_DEPTH=1`), the server
   reports `WVD1` v3 and `active_fps_divider > 1`, DXVK scans D3D11 vertex
   shader DXBC bytecode at creation time (`dxvk_wivrn_avatar_mv_dxbc.h`) for
   the anti-DCE dual-magic signature injected by the Unity UPM+NDMF avatar
   plugin (`0x3F57564D` paired with `unity_ObjectToWorld[0].x` and `0x3F535731`
   or `0x3F535732` paired with `UNITY_MATRIX_VP[0].x`, without relying on
   stripped `RDEF` reflection).
   - Inside the active stereo scene render pass, tagged `TRIANGLE_LIST` draws
     with `depthWrite=true` and no GS/tessellation are snapshotted purely on
     the CPU (zero render-pass interruption), including `curM`/`curVP` (with
     row/column-major self-check) and ABA-free monotonic `DxvkBuffer` IDs.
   - After the scene pass ends (inside `wivrnDepthDispatch`), DXVK maintains a
     two-layer history cache (`SubmeshState` + double-buffered compact `float3`
     `VbPoolState`, dispatching `extract_pos.comp` at most once per mesh per
     frame, plus optional async `[minV, maxV]` IB scanning for large shared
     `DynamicVBO` rings). Same-frame duplicate `(IB, firstIndex, indexCount,
     vertexOffset, eye, passKind)` draws are skipped by default. New or
     discontinuous instances prime their history before replay.
   - Experimental patch 0010 can keep a tracked instance when a second one
     appears. Both eyes must independently agree on the winning model matrix.
     Only pairs with the same vertex slice and layout and identical VP within
     each eye qualify. Measured in units of the previous mean model scale,
     one origin must move at most 0.25 and the other at least 1.0. Scale
     changes above 10%, missing history or a frame discontinuity disable
     matching. This tracks continuity, not player identity. A shared model
     origin or simultaneous first appearance remains ambiguous.
   - A single low-res (`dstWidth*2 x dstHeight`, `VK_CULL_MODE_NONE`) graphics
     pass replays the previous/current vertex pools to compute Vulkan NDC
     motion from two perspective-correct interpolated clip positions. Absolute
     mode subtracts the previous dynamic position from the current position.
     Residual mode uses the previous camera on current geometry as the origin,
     discarding BlendShape teleport jumps (`> DXVK_WIVRN_AVATAR_MV_MAX_JUMP`),
     excessive vectors (`> 0.75`), and pixels occluded or hollowed out by
     alpha-cutout against the real scene depth (`DXVK_WIVRN_AVATAR_MV_DEPTH_TOL`).
   - `dxvk_wivrn_mv_quantize.comp` quantizes the replay target into sentinel-
     encoded `int16_t[2]` (`(0,0)` non-avatar/occluded, `(-32768,-32768)`
     valid zero vector, `[-32767,+32767]` mapped to `±2.0` NDC) and computes
     tight per-eye half-open bounding boxes `mvBbox[2][4]` via queue-family
     atomics.
5. **Publish** (worker thread `dxvk-wivrn-depth`). The worker waits, without
   blocking the game, until the command list that wrote the buffer has
   completed, copies depth (and tightly packed `mvPixels` with
   `SlotFlagHasResidualMv` when `server.version >= 3`) into the next slot of
   the `WVD1` ring (`256`-byte `SlotHeader` in v3, `192`-byte `SlotHeaderV2`
   in v2, both sharing bytes `0..183` including `viewMatrix[2][12]`,
   `poseFlags`, `ipdWorld`, and `detectedNearZ/FarZ`) under the slot's
   seqlock, commits `latest_frame_seq`, and sends the 24-byte `WVDP` ping to
   `127.0.0.1:9022` through `ws2_32` loaded at run time. The server computes
   conservative SpaceWarp motion via
   `app_delta = E_prev * V_prev * inv(V_cur) * inv(E_cur)` and the client
   adds legacy XY residuals or replaces avatar XY and approximates Z motion as zero.
   Three readback slots let up to three frames be in flight. A frame whose GPU
   work takes longer than 100 ms is dropped.

The depth buffer must be sampleable, so with `DXVK_WIVRN_DEPTH=1` every D3D11
depth-stencil texture gets `VK_IMAGE_USAGE_SAMPLED_BIT` (compute and fragment
read), and when `DXVK_WIVRN_AVATAR_MV=1` D3D11 vertex and index buffers also
get `VK_BUFFER_USAGE_STORAGE_BUFFER_BIT`.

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
| `DXVK_WIVRN_DEPTH_NEAR` / `_FAR` | auto (`0.001` / `1000` fallback) | Camera clip planes in metres. When unset, auto-detected per eye from the matched projection matrix `P` (including infinite far); setting either overrides that plane |
| `DXVK_WIVRN_DEPTH_POSE` | `1` | Export stereo World-to-View camera matrices (`viewMatrix[2][12]`, `ipdWorld`, `poseFlags`) and auto-detect clip planes from VS constant buffers |
| `DXVK_WIVRN_DEPTH_CAMERA_GUARD` | `1` | Set to 0 before launch to disable the 0009 camera guard, 0012 stereo isolation and screen position arbitration. |
| `DXVK_WIVRN_DEPTH_FILTER` | `min` | `nearest` takes one tap per output pixel instead of the closest of up to 4x4 |
| `DXVK_WIVRN_DEPTH_LOG=1` | off | Log every 5 s: captured, published, latency from recording to publish, drops, and avatar MV counts |
| `DXVK_WIVRN_AVATAR_MV` | `1` (with `DXVK_WIVRN_DEPTH=1`) | Enable tagged avatar motion and `WVD1` v3 export |
| `DXVK_WIVRN_AVATAR_MV_ABSOLUTE` | `1` | Use total screen displacement when negotiated. Set to 0 for legacy residuals. |
| `DXVK_WIVRN_AVATAR_MV_CLONE_HISTORY` | `0` | Patch 0010 only. Opt into conservative tracking across separated duplicate draws. |
| `DXVK_WIVRN_AVATAR_MV_STATS` | `0` | Log per-frame jump, clip, magnitude and depth rejection counts. Counts include overdraw. Disable for performance measurements. |
| `DXVK_WIVRN_AVATAR_MV_MAX_JUMP` | `0.35` | Maximum per-frame local-space vertex displacement in metres before BlendShape-jump discard |
| `DXVK_WIVRN_AVATAR_MV_DEPTH_TOL` | `0.05` | Relative depth tolerance (combined with 0.02 m absolute floor) for scene depth gating against occlusion and alpha-cutout |

With `DXVK_WIVRN_DEPTH_LOG=1`, `oblique_skipped` counts rejected passes
within each five-second logging interval. Several passes can belong to one
mirror in one frame. The one-second status snapshots share that counter.
Patch 0009 also reports `camera_guard`, `pose_protected` (conflicting passes
whose matrices were not adopted on a shared depth image), `camera_choices`
(continuity decisions or verified-view overrides) and each pass's
`tested_writes`, `pose_flags` and `eye0_pos`. The chosen pass identifies the
capture point. Its pose may come from an earlier writer on the same image.
These are pass counters and sampled diagnostics, not per-frame attribution.
Diagnostics are written to `/dev/shm/wivrn_ext_depth.status`, including
`avatar_shaders=`, `avatar_draws=`, `avatar_replayed=`, `avatar_skipped=`,
`avatar_ambiguous=`, `mv_bbox0=`, and `mv_bbox1=`.

Patch 0011 adds optional [VRChat camera globals](https://creators.vrchat.com/worlds/udon/vrc-graphics/vrchat-shader-globals/)
to this status file. Rebuild the PC avatar with the Unity tagger's
`Tools > WiVRn SpaceWarp > Tag VRChat Camera Globals (Diagnostic)` enabled.
Enable depth, avatar MV and depth logging. No SHM changes are required.

- The top-level `vrc_normal`, `vrc_mirror`, `vrc_photo`, `vrc_face` and
  `vrc_invalid` counters accumulate tagged indexed draws per context, including
  small targets. Compare deltas. Special flags may overlap. Per-pass counts
  describe the sampled frame only. Normal draws can include custom cameras.
- `modes` lists mirror, camera and face mirror flags. `screen_pos` and
  `screen_rot` describe the last valid sample. `last_mirror_pos` retains the
  most recent valid mirror origin across subsequent non-mirror draws.
- Missing markers disable diagnostics for that shader. Unreadable buffers,
  non-finite data, unknown modes and non-unit rotations increment
  `vrc_invalid`. Patch 0011 alone only records observations.

Patch 0012 resolves the stereo view of each pass when it ends. A later
pass can capture the shared attachment while the selected pose comes from
an earlier pass. Before counting duplicate submeshes or updating history,
exclude draws whose verified pass camera conflicts with the selected pose.
This also applies to staged pre-clear captures. The comparison uses the left
eye position (half a virtual IPD tolerance), right/up axis dot products
(minimum 0.999), and oblique projection flag. Missing or unverified poses
keep the old depth-image fallback. Same-camera duplicate rules still apply.

For avatars carrying 0011 markers, consistent normal-mode `screen_pos`
observations can also break a tie between two verified scene poses, even
with logging off. One left eye must be within 1.5 of its virtual IPDs of
the screen origin and the other farther than 6 of its own. A spread over
one IPD along any axis disables this hint for the pair. Single camera
teleports remain valid. No pose is synthesized from the shader globals.

With logging enabled, `avatar_other_camera` counts excluded draws for
winning captures only. These draws are outside `avatar_draws` and
`avatar_skipped`. `screen_choices` counts arbitration decisions using the
screen hint. Both counters reset at the five-second stats interval.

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

- Equal-size auxiliary views present at startup can still win without
  history. A single pass can also lock onto the first verified camera in
  its constant buffers. Camera choice does not disambiguate multiple
  avatar instances that share the same submesh key.
- Mirror filtering depends on detecting oblique terms in the projection.
  An ordinary projection or one without usable stereo constants can still
  enter the size and depth-write ranking. The main camera's depth describes
  the mirror surface and cannot recover motion inside the reflection.
- **Near/far auto-detection requires `P * V == VP`.** When `DXVK_WIVRN_DEPTH_POSE=1`
  and `P`, `V`, and `VP` are matched in the scene pass's VS constant buffers
  without oblique projection terms, per-eye `near_z`/`far_z` (and infinite far)
  are adopted automatically unless overridden via `DXVK_WIVRN_DEPTH_NEAR` /
  `_FAR`. Otherwise those variables (default `0.001` / `1000`) are used.
- Capturing at the submit assumes nothing reuses the scene depth buffer
  between the last scene pass and the VR submit. Pre-clear and draw-clear
  capture handles Unity clearing depth before `Submit`.
- Only tagged avatar vertex shaders carrying the dual-magic contract
  (`0x3F57564D` + `0x3F535731`/`0x3F535732`) emit dynamic MV;
  untagged avatars and world geometry fall back cleanly to static camera-pose
  SpaceWarp reprojection.
- The flip and eye order defaults come from the gaze VRS settings that work
  in VRChat, not from a depth test in the headset.

## Tests

- `bash scripts/test-wivrn-depth-e2e.sh` builds `tests/e2e/d3d11_depth_probe.cpp`,
  runs it under Wine with the built DLLs, and plays the WiVRn server in
  `tests/e2e/test_wivrn_depth_e2e.py`: it creates the shared memory file, asks
  for 64x48 at 12 bit, listens for pings, and checks the published depth against
  the probe's scene (10 m, with a 1 m rectangle in a different quarter of each
  eye) for 1x and 4x MSAA, reversed and standard Z, with and without the Y flip.
  The mirror cases cover a larger target, a draw-heavy same-size target,
  and a mirror rendered after a live or pre-cleared main scene.
  Normal-projection cases cover shared depth overlays, same-size secondary
  targets in both orders, pre-clear fallback, missing poses and a real
  camera teleport with a snap turn. It also checks that two flushes per frame give one depth frame and one ping.
  `--with-vrs` turns gaze VRS on as well, `--validate` adds the Khronos
  validation layer.
- `bash scripts/test-wivrn-avatar-mv-e2e.sh --validate` builds
  `tests/e2e/d3d11_avatar_mv_probe.cpp` and runs 19 Wine + RADV scenarios via
  `tests/e2e/test_wivrn_avatar_mv_e2e.py` verifying DXBC dual-magic detection
  (including Surface Shader `/O3`, row-major CBs, outline `0x3F535732`, and SPI
  2-layer stereo arrays), exact NDC sign checks (`+10%` right -> `dx=+0.20`,
  `+10%` down -> `dy=+0.20`), `FP16` vertex extraction, mirror-pass decoy
  isolation, outfit toggle recovery, BlendShape jump discard, occlusion &
  alpha-cutout scene depth gating, same-frame clone ambiguity suppression,
  loss and recovery of valid zero motion as a clone enters and leaves view,
  large shared `DynamicVBO` `[minV, maxV]` scanning, `.status` diagnostics,
  and `WVD1` v2 server backwards compatibility with 0 Vulkan validation errors.
- Add `--draw-clear` on 0013 for partial viewports, scissors, multiple
  instances, the quarter-write boundary, a true per-eye fullscreen clear,
  successive inferred clears, explicit clears and equal-size scene redraws.
- Add `--shared-camera` on 0012 for shared-depth camera isolation, cold
  starts in both pass orders, conflicting hints, logging disabled, rotation
  in place, same-view subpasses, toggling the second camera and pre-clear.
- Add `--camera-globals` on 0011 to test packed constants, invalid values,
  missing markers and the same compiled shader across mirror and main passes.
- Add `--clone-history` to the Avatar test command with the 0010 build to run
  six additional cases for duplicate tracking, draw order, one-eye ambiguity,
  close instances, a distant survivor and missing history.
- `bash scripts/test-gaze-bridge.sh` builds and runs host unit tests including
  `tests/wivrn_depth_pose_unit.cpp` (WVD1 v2) and
  `tests/wivrn_avatar_mv_unit.cpp` (WVD1 v3 ABI, v2 prefix compatibility, and
  sentinel quantization).
