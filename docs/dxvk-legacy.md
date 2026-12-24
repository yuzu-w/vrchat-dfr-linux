# VRChat 的 DXVK Legacy 测试版

基于 DXVK `2cae043bdf767c8a7a2e0ee8d41537acfe773e8e` 与该提交锁定的依赖。DLL 版本标识为 `v2.7.1-668-g2cae043bdf767c8-dfr-wivrn-r2`，目标为 Windows x86-64。

## 在这台机器上切换

1. 退出游戏并完全退出 Steam，再启动 Steam。打开 VRChat 的属性，在兼容性里指定 `proton-ge-11-14-rtsp-se4-p13-legacy-dfr`。
2. 保留当前启动参数中的 `PROTON_DXVK_LEGACY=1`。该副本只有 Legacy 的 64 位 d3d11.dll 和 dxgi.dll 换成了测试版。设为 0 会切回原来的 3.1.1 补丁版。原装 Proton 的 Legacy 未改动。
3. 启动前保存工作。首次对照可保持 72 Hz、半帧、关闭游戏 MSAA。当前诊断配置只匹配 8256×4324、格式 97、单采样。若游戏实际尺寸不一致，即使启动参数含有 DFR 开关，也可能不附加 VRS。
4. 进入世界后确认状态文件时间正在更新，并查看 foveated_passes_per_s 和 foveated_draws_per_s。半帧模式下同时核对深度发布与 Avatar 回放计数。没有匹配的 Avatar 时，回放可以为零。
5. 回退时退出游戏，在兼容性列表选回 `proton-ge-11-14-rtsp-se4-p13`，保留 `PROTON_DXVK_LEGACY=1` 再启动。遇到显卡重置就停止复测。

```bash
dist/gaze/dfrctl --config "$HOME/.config/vrchat-dfr/diagnostic.conf" status
stat -c '%y %n' "$HOME/.config/vrchat-dfr/diagnostic.conf.status" /dev/shm/wivrn_ext_depth.status
grep -E '^(captured|published|avatar_replayed|chosen)=' /dev/shm/wivrn_ext_depth.status
```

## 移植与重建

从仓库根目录运行 `scripts/build-dxvk-legacy.sh`，需有 Meson、Ninja、MinGW-w64 和 glslangValidator。默认读取已有的 `.work/dxvk-build` Git 缓存，也可通过 DXVK_LEGACY_CACHE 指向有完整递归子模块和上述提交的副本。构建在独立目录展开，使用 --prepare-only 可只生成源码。输出目录是 `dist/dxvk-legacy-2cae043-dfr`。脚本不会安装到 Proton。

- 从 patches/dxvk 的 0001 到 0015 复用 DFR、深度、姿态、Avatar MV 和着色器源码。Legacy 专用的 [接入补丁](../patches/dxvk-legacy/0001-legacy-hooks.patch) 覆盖 D3D11、DXVK 渲染、资源跟踪、Vulkan 加载与 Meson。后续上游补丁若修改既有 DXVK 文件，需要单独复核 Legacy 接入点。
- 保留 Legacy 的命令线程同步。开启深度导出时在上下文锁内排入深度提交并显式刷新。旧版传入的图像视图直接用于清除前捕获。
- 启用 VRS 时使 MSAA 渲染经过主命令缓冲区，以便附加着色率图和设置动态状态。关闭扩展时保留原始 MSAA 路径。开启模板的深度格式在同步时同时覆盖深度和模板，着色器仍只读取深度。

## 验证

在隔离的 Wine 前缀和 RADV 核显上测试。最终 74 份验证日志均无错误且测试 DLL 哈希与安装的副本一致。包括 8 组 DFR、19 组深度、46 组 Avatar MV 和 1 组 8256×4324 真实尺寸模拟眼动。两眼全速着色区各为 8.01%。未实测 VRChat、头显或 RX 7900 XTX 上的长期稳定性。测试脚本使用独立的临时目录，避免 Wine 读取含中文的配置路径失败。

```bash
export DXVK_OUTPUT_DIR="$PWD/dist/dxvk-legacy-2cae043-dfr"
export DFR_E2E_DIR="$(mktemp -d /tmp/legacy-dfr.XXXXXXXX)"
bash scripts/test-dxvk-e2e.sh
bash scripts/test-wivrn-depth-e2e.sh --with-vrs --validate --seconds 2
bash scripts/test-wivrn-avatar-mv-e2e.sh --with-vrs --packed-depth --validate --draw-clear --shared-camera --camera-globals --clone-history
```
