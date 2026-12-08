# Xiaomi Pad 6S Pro 12.4 (`sheng`) — Native-Parity Linux Workstation & LineageOS 23.2 Stack

> **Android 16 (LineageOS 23.2) + Bare-Metal Debian 13 KDE Plasma 6 Wayland Workstation on Snapdragon 8 Gen 2 (`SM8550-AB`)** — featuring a custom **Qualcomm Iris3 VA-API 1.22** hardware video driver, **5× SDM HWC Multi-Plane Zero-Copy Direct Scanout**, **Turnip KGSL UBWC Wayland WSI**, **Universal USB-C Dock & Dynamic External Display Engine**, and **Conditional Android 16 Desktop Windowing**.

---

## Overview / 项目简介

This repository consolidates the full open-source implementation, device tree, `VmTerminalApp` HWC bridge, AOSP/LineageOS patch series, and engineering documentation that turns the **Xiaomi Pad 6S Pro 12.4 (`sheng` / `SM8550-AB`)** into a dual-mode Android 16 + bare-metal Linux desktop workstation **matching or outperforming Native Android Chrome** on the same silicon — with zero `/dev/kvm` requirement, **SELinux Enforcing**, and full hardware acceleration.

本仓库完整汇总了 **小米平板 6S Pro 12.4（`sheng` / SM8550-AB）** 在 LineageOS 23.2（Android 16）上构建「**原生级性能 Linux 桌面工作站 + 2K120Hz 外接显示系统**」的全部开源自研源码、设备树、`VmTerminalApp` 零拷贝 HWC 桥接层、AOSP 跨仓库补丁集及架构文档：

- **Bare-Metal Linux Desktop (`Debian 13 + KDE Plasma 6 Wayland`)**: Runs directly on the Android GKI 5.15 kernel (`/mnt/deb_root`, zero hypervisor overhead), starts on demand, freezes in `cgroup.freeze` on screen-off, and shuts down cleanly.
- **Custom Qualcomm SM8550 Iris3 VA-API 1.22 Driver (`msm_drm_drv_video.so`)**: Enables official ARM64 Google Chrome 157, `ffmpeg`, and `mpv` to decode **H.264 / HEVC (8 & 10-bit) / VP9 (8 & 10-bit altref) / AV1 (8 & 10-bit global motion)** directly on `/dev/video32` (true zero-copy `V4L2_MEMORY_DMABUF` into Chrome VA surfaces on 8-bit NV12 + Turnip Vulkan `R16→R8`/`R16G16→R8G8` GPU blit for 10-bit `P010`) and hardware encode **H.264 / HEVC** on `/dev/video33` — bit-exact **`PSNR: inf`** across real YouTube, Bilibili, and Douyin streams with **`0` firmware errors**.
- **5× SDM Multi-Plane Zero-Copy Direct Scanout + Hardware Cursor + Hardware Night Light**: Custom KWin 6.3 HWC backend (`kwin_wayland_sheng`) + `VmTerminalApp` (`linux_hwc_jni.cpp`) passes maximized Chrome (`ABGR8888 UBWC`), static Plasma taskbar, occlusion-cropped wallpaper, and a `128×128` Hardware Cursor directly to Qualcomm SDM hardware overlay planes (`usesClientComposition=false`), paired with SurfaceFlinger `1015` DPU color-transform Night Light.
- **Turnip KGSL UBWC `zwp_linux_dmabuf_v1` WSI + Native Qt6 Vulkan**: Implicit Vulkan layer (`libVkLayer_sheng_drm.so`) intercepts Wayland swapchains to export true UBWC DMA-BUFs (eliminating Turnip KGSL's `wl_shm` CPU copy fallback), enabling `plasmashell` & Qt6 apps on native `QSG_RHI_BACKEND=vulkan` and Chrome on native Skia `GaneshVulkan`.
- **SM8550 WALT Mid-Core Scheduling & 8-Core Exposure**: Session-scoped `core_ctl` disable (`cpu3`/`cpu7`) exposes all 8 cores (`nproc=8`) while Linux runs (restoring stock Android battery policy on freeze/stop), and foreground `uclamp.min` (`28%`/`30%`) lifts Chrome/KWin off tiny A510 cores onto A715 mid cores just like Native Android.
- **Input-Driven Adaptive Refresh (`30 / 60 / 144 Hz` LCD & `60 / 120 Hz` External DP SW Pacing)**: Instant `144 Hz` / `120 Hz` on touch/pointer/keyboard, stepping smoothly down to `60 Hz` after `1.5s` input quiet (even under continuous web `requestAnimationFrame` loops, with zero external DP hardware retrains) and `30 Hz` at static idle.
- **Universal USB-C Dock Compatibility, Dynamic External Display Engine & Conditional Desktop Windowing**:
  - Kernel-disassembly-verified (`msm_drm.ko`/`ps5169.ko`/`altmode-glink.ko`) `19-sheng-dp-guard.sh` (`0.00%` idle CPU, `debugfs_mounts=0`): full DPCD capability negotiation (`0000..0013`, `0060/0061/0090`, `0202..0206`, `0210..0217`, `0246`, `0400..040B`, `0500..050B`), dynamic SM8550 `widebus_mode=1` pixel-clock scaling (`min(675000, rate*lanes/6)` — full 4-lane direct 4K@60/2K@144 uncompressed or DSC alongside 2-lane USB3+DP docks), upstream Linux DRM OUI + USB VID:PID quirk database (`dock_quirks.conf`), smart DSC policy with self-learning blacklist rollback (`dock_learned_quirks.conf`), `DPCD 0x0246 bit5` no-Sink-CRC & branch-30bpp clean-lock validation, shared atomic debugfs lock, universal idle USB3 NIC U3 quiesce, and `batterysecret` PD `DR_SWAP` pause while DP is active.
  - Power-user CLI (`sheng-dock-ctl status|quirks|set|trial-dsc|reset-learned|retrain|modes|diag`) + **99-assertion** multi-dock host simulation suite (`test_dock_compat.sh`).
  - Minimalist `ShengExtDisplay` v1.5 (Material Design 3 dynamic resolution & refresh-rate selector adapting to any 1080p/2K/4K/ultrawide monitor via `parentModeId=-1` native mode filtering, 4 display modes with `external_only` Display-0 failsafe + auto self-heal, Extend-mode Primary Display switcher, HWC hardware `SOLID_COLOR` brightness dim layer, MD3 & KDE Plasma 6 OSD, and **Conditional Android 16 Desktop Windowing** Quick Settings tile).
- **Hardware Peripherals & Audio**: Native `sheng-kbd-keepalive` (MiDevAuth mutual auth for Xiaomi Nanosic 8030 magnetic keyboard), 8KHz coalesced `sheng-input-mux` + `T88-2.4G` `fnmode=2` kernel `EVIOCSKEYCODE_V2` brightness remap + `#LINUX_KEY_LOCK`, PipeWire `512/48000` ↔ AAudio ring bridge (`0` underruns), and persistent TLS Wireless ADB.

---

## Verified Performance: Linux Chrome vs. Native Android Chrome (Same SM8550 Hardware)

Measured live on **Xiaomi Pad 6S Pro (`SM8550-AB`)** using identical local workloads (`anim_scroll`, `1080p60 H.264/AV1`, `idle`) and `simpleperf` hardware cycle counters:

| Workload & Metric | Before Full-Stack Optimization | **After (Linux Full-Stack)** | Native Android Chrome (`com.android.chrome`) | Result |
| :--- | ---: | ---: | ---: | :--- |
| **Smooth Scroll + CSS Anim FPS** | `51.4 FPS` | **`59.0 – 60.0 FPS`** | `59.8 FPS` | **Native parity (`+8.6 FPS`)** |
| **Scroll: Chrome GPU CPU / 4s Cycles** | `37.4%` / `2,131M` | **`16.9%` / `756M` (`-64.5%`)** | `31.6%` / `1,860M` | **2.5× fewer GPU CPU cycles than Native** |
| **Scroll: Renderer `Compositor` CPU / Wait** | `54.9%` / `4.1%` | **`29.6%` / `0.6%`** (`100%` A715 mid cores) | `36.3%` / `0.5%` | **Beats Native** |
| **Maximized Browser Scroll: KWin / L2 Total / GPU** | `32.8%` / `81.7%` / `12.0%` | **`5.15 – 7.30%` (`zfq0=0%`) / `42.0%` / `5.66%`** | `0%` / `83.8%` (120Hz) / `9.2%` | **5× SDM `DEVICE` overlays, KWin `-84%`** |
| **Maximized 1080p60 H.264: KWin / L2 Total / GPU** | `32.8%` / `84.2%` / `16.7 – 23.0%` | **`3.76%` (`zfq0=0%`) / `41.95%` / `7.06 – 7.61%`** | `0%` / `43.7%` / `0.0%` | **L2 CPU beats Native; GPU `-60%`** |
| **1080p60 H.264: Chrome GPU+VAAPI / `dmabuf` FDs** | `38.6%` / `231 FDs` | **`23.7%` / `106 FDs`** (`970/970` direct V4L2, `vk_blit=0`) | `62.3%` (`MediaCodec+hwcodec`) | **2.6× lower than Native, `-54%` FDs** |
| **1080p60 AV1 Direct Zero-Copy / FW Errors** | `258 FDs` / `15+` AV1 FW errors | **`122 FDs` (`1,065/1,065` direct, `0` drops, `0` errors)** | — | **16/16 YT/Bili + 4/4 Douyin `PSNR: inf`** |
| **Desktop Static Idle (`plasmashell` / `kwin` / host daemons)** | `3.1 – 4.2%` (`180/s`) / `4.2%` forks | **`0.00%` / `0.00%` / `0.00%`** (`30.00 Hz` LCD, `-6.8°C`) | — | **Zero idle spin** |

---

## Repository Structure / 仓库目录结构

```text
.
├── device/xiaomi/sheng/                  # Complete Xiaomi Pad 6S Pro (sheng) LineageOS 23.2 device tree
│   ├── linux_desktop/                    # Bare-metal Debian + KDE Plasma 6 Wayland workstation components
│   │   ├── chrome_gpu/vaapi_iris3/       #   Qualcomm SM8550 Iris3 VA-API 1.22 driver (H.264/HEVC/VP9/AV1)
│   │   ├── chrome_gpu/                   #   GaneshVulkan Chrome wrapper & Qt6 Vulkan gpu_env.sh
│   │   ├── kwin_hwc/                     #   KWin 6.3 HWC multi-plane direct scanout + HW cursor backend
│   │   ├── vk_drm_layer/                 #   Turnip KGSL DRM layer + UBWC Wayland WSI + DMA_BUF sync fix
│   │   ├── sheng_nightlight/             #   KWin Night Light plugin (SF 1015 DPU PCC + batched GL fallback)
│   │   ├── input_mux/                    #   Unified 8KHz evdev/HID mux + T88 fnmode=2 remap + #LINUX_KEY_LOCK
│   │   ├── kbd_keepalive/                #   Nanosic 8030 magnetic keyboard MiDevAuth keepalive daemon
│   │   ├── pipewire_aaudio/              #   PipeWire 512/48kHz <-> AAudio shared-memory bridge
│   │   ├── sysctrl_helper/               #   Android root system controller (WALT uclamp, 8-core core_ctl, SF 1015)
│   │   ├── dbus_bridges/                 #   Zero-poll KDE Power/Network/BT/Audio/Brightness D-Bus bridges
│   │   ├── bwrap/ & scaling/             #   Sandbox & HiDPI helpers
│   ├── extdisplay/                       # Universal USB-C dock & dynamic external display stack + Desktop Windowing
│   │   ├── app/                          #   ShengExtDisplay v1.5 (minimalist dynamic resolution/Hz MD3 UI, OSD, QS Tiles)
│   │   ├── helper/                       #   ShengExtHelper (DisplayTopology, HWC dim layer, DesktopWindowingController)
│   │   ├── dpfix/ & daemon/ & hotkey/    #   DPCD/OUI guard, dock_quirks.conf, sheng-dock-ctl CLI, 99-test matrix, daemon
│   │   └── wireless_adb/                 #   Persistent TLS Wireless ADB service
│   ├── init/ & scripts/                  # Boot, Magisk preseed orchestration, and init_boot patch helper
│   ├── preseed/                          # Open-source script templates ONLY (no personal DBs or 3rd-party binaries)
│   └── overlay/ sepolicy/ configs/ ...   # Device overlays, SELinux policies, audio/media configs, stylus support
├── packages/modules/Virtualization/      # Full modified VmTerminalApp (multi-plane HWC JNI, adaptive refresh, AAudio)
├── patches/                              # Clean `git format-patch` series for all 10 modified AOSP/LineageOS repos
│   ├── packages_modules_Virtualization/  #   17 patches
│   ├── device_xiaomi_sm8550-common/      #    5 patches
│   ├── build_soong/                      #    5 patches
│   ├── packages_apps_Launcher3/          #    4 patches
│   ├── external_mesa3d/                  #    1 patch  (Turnip KGSL WSI)
│   ├── device_qcom_sepolicy/             #    1 patch
│   ├── device_qcom_sepolicy_vndr_sm8550/ #    1 patch  (Gunyah AVF neverallow fix)
│   ├── vendor_lineage/                   #    1 patch  (VmTerminalApp EPPE allowlist)
│   ├── system_sepolicy/                  #    1 patch  (vmlauncher_app audio services)
│   └── system_core/                      #    1 patch  (hosts telemetry null-route)
├── manifests/sheng.xml                   # Local manifest template for LineageOS 23.2
├── tools/                                # Helper scripts (`adb-pad`, `repo-profile`)
└── docs/                                 # Architecture, build & flash guide, branch map, and verified status
```

---

## Documentation / 详细文档

- [Architecture & Dual-Mode Workstation Design](docs/architecture.md)
- [Build, Incremental Sync & Safe Flashing Guide](docs/build-and-flash.md)
- [Repository & Branch Map](docs/branch-map.md)
- [Root & Integrity Architecture (Template Guide)](docs/integrity-and-root.md)
- [Verified Feature & Benchmark Status](docs/PROJECT_STATUS.md)
- [Preseed Staging Instructions (No Secrets / No 3rd-Party Binaries)](device/xiaomi/sheng/preseed/README.md)

---

## Applying to a LineageOS 23.2 Tree / 快速集成指南

1. Sync **LineageOS 23.2** (Android 16) and place `manifests/sheng.xml` into `.repo/local_manifests/` (adjusting remotes to your local/upstream mirrors).
2. Copy `device/xiaomi/sheng/` into `<AOSP_ROOT>/device/xiaomi/sheng/`.
3. Apply the patch series in `patches/` to each corresponding repository with `git am`:
   ```bash
   for pdir in patches/*; do
     # Map e.g. patches/packages_modules_Virtualization -> packages/modules/Virtualization
     echo "Apply $pdir with git -C <repo_path> am $pdir/*.patch"
   done
   ```
   *(Or replace `<AOSP_ROOT>/packages/modules/Virtualization/android/TerminalApp` directly from this repo.)*
4. Supply proprietary vendor blobs (`vendor/xiaomi/sheng`, `vendor/xiaomi/sm8550-common`) and optional third-party preseed binaries locally (see [`device/xiaomi/sheng/preseed/README.md`](device/xiaomi/sheng/preseed/README.md)).
5. Build with `breakfast sheng && m` (see [`docs/build-and-flash.md`](docs/build-and-flash.md) for incremental module builds and safe flashing rules — **never** wipe `/persist` or relock the bootloader on cross-region hardware).

---

## Security & Privacy Notice / 安全声明

- This repository ships **source code, patches, and open-source configuration templates only**.
- **Zero** private keys, `keybox.xml`, personal `magisk.db`, personal `custom.pif.prop`, device serials, LAN IPs, OEM proprietary blobs, or third-party closed-source APKs/binaries are included.
- All runtime services keep **SELinux Enforcing** (`0` permissive domains) and `debugfs` unmounted (`0` mounts).

## License

Original source code and modifications in this repository are released under the **Apache License 2.0** (see [`LICENSE`](LICENSE)), except where individual components retain their upstream open-source licenses (e.g., KDE/KWin LGPL/GPL headers, Bubblewrap LGPL-2.0+, Mesa MIT).
