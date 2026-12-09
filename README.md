# Xiaomi Pad 6S Pro 12.4 (`sheng`) — Native-Parity Linux Workstation & LineageOS 23.2 Stack

> **Android 16 (LineageOS 23.2) + Bare-Metal Debian 13 KDE Plasma 6 Wayland Workstation on Snapdragon 8 Gen 2 (`SM8550-AB`)** — featuring a custom **Qualcomm Iris3 VA-API 1.22** hardware video driver, **5× SDM HWC Multi-Plane Zero-Copy Direct Scanout**, **Turnip KGSL UBWC Wayland WSI**, **Universal USB-C Dock & Dynamic External Display Engine (`132/132` verified)**, **3-Tier Zero-Spin Adaptive HWC Pacing (`about:blank` `1.86%` CPU)**, and a **One-Command From-Scratch Community Build Flow**.

---

## Overview / 项目简介

This repository provides everything needed for any developer to build **LineageOS 23.2 (Android 16)** and the **bare-metal Debian 13 + KDE Plasma 6 Linux Workstation** for the **Xiaomi Pad 6S Pro 12.4 (`sheng` / `SM8550-AB`)** from scratch — matching or outperforming Native Android Chrome on the same silicon, with zero `/dev/kvm` requirement, **SELinux Enforcing**, and full hardware acceleration.

本仓库提供从全新 **LineageOS 23.2（Android 16）** 一键从零构建 **小米平板 6S Pro 12.4（`sheng` / SM8550-AB）**「**原生级性能 Linux 桌面工作站 + 2K120Hz 全兼容外接显示系统**」所需的全部开源源码、设备树、`manifests/sheng.xml`、14 仓库全量补丁集（49 个补丁 100% 干净应用）与自动化构建脚本：

- **One-Command From-Scratch Build Flow**: Public upstream `manifests/sheng.xml` + idempotent [`tools/apply-to-aosp.sh`](tools/apply-to-aosp.sh) (syncs `device/xiaomi/sheng` + applies all **14 repos / 49 patches**) + [`tools/build-linux-workstation.sh`](tools/build-linux-workstation.sh) (builds & installs all native Debian 13 arm64 workstation components + Android Bionic `kbd_keepalive`). Vanilla LineageOS builds work cleanly out of the box; GApps and optional Xiaomi apps are auto-detected.
- **Bare-Metal Linux Desktop (`Debian 13 + KDE Plasma 6 Wayland`)**: Runs directly on the Android GKI 5.15 kernel (`/mnt/deb_root`, zero hypervisor overhead), starts on demand, freezes in `cgroup.freeze` on screen-off, and shuts down cleanly.
- **Custom Qualcomm SM8550 Iris3 VA-API 1.22 Driver (`msm_drm_drv_video.so`)**: Enables official ARM64 Google Chrome 157, `ffmpeg`, and `mpv` to decode **H.264 / HEVC (8 & 10-bit) / VP9 (8 & 10-bit altref) / AV1 (8 & 10-bit global motion)** directly on `/dev/video32` (true zero-copy `V4L2_MEMORY_DMABUF` into Chrome VA surfaces on 8-bit NV12 + Turnip Vulkan `R16→R8`/`R16G16→R8G8` GPU blit for 10-bit `P010`) and hardware encode **H.264 / HEVC** on `/dev/video33` — bit-exact **`PSNR: inf`** across real YouTube, Bilibili, and Douyin streams with **`0` firmware errors**.
- **5× SDM Multi-Plane Zero-Copy Direct Scanout + Hardware Cursor + Hardware Night Light**: Custom KWin 6.3 HWC backend (`kwin_wayland_sheng`) + `VmTerminalApp` (`linux_hwc_jni.cpp`) passes maximized Chrome (`ABGR8888 UBWC`), static Plasma taskbar, occlusion-cropped wallpaper, and a `128×128` Hardware Cursor directly to Qualcomm SDM hardware overlay planes (`usesClientComposition=false`), paired with SurfaceFlinger `1015` DPU color-transform Night Light.
- **Zero-Spin 3-Tier Adaptive HWC Pacing (`P0+P1`) & Focus-Loss Debounce**: Eliminates `144 Hz` `HwcChoreo` spin via `ShouldUseDirectChoreographer()` timerfd handoff (`144/120 Hz` Peak -> `60 Hz` Low60 at `1.5s` -> `30 Hz` Low30 `FIXED_SOURCE` / `1:4` external after `2s` quiet & sustained `<=23 FPS` submits, with `>=26.5 FPS` anti-trap escape for 60fps video, `300ms` static pause & `800ms` `0Hz` vote drop), paired with `600ms` `DisplayActivity` focus-loss debounce and `external_only` Display-0 focus-theft suppression — cutting idle browser CPU to **`1.86%`** (`about:blank`), internal rAF idle to **`9.06% @ 30Hz`**, and external `external_only` rAF idle to **`10.90%`**.
- **Turnip KGSL UBWC `zwp_linux_dmabuf_v1` WSI + Native Qt6 Vulkan + 3-Layer Black-Screen Hardening**: Implicit Vulkan layer (`libVkLayer_sheng_drm.so`) intercepts Wayland swapchains to export true UBWC DMA-BUFs (eliminating Turnip KGSL's `wl_shm` CPU copy fallback), enabling `plasmashell` & Qt6 apps on native `QSG_RHI_BACKEND=vulkan` and Chrome on native Skia `GaneshVulkan`. Hardened against Qt 6.8 `AppletPopup` Wayland races, transient null `wl_surface` / `VK_NULL_HANDLE` surface-query crashes, and `plasmashell` reconnect deadlocks via per-`wl_display` cached `zwp_linux_dmabuf_v1` (single `wl_registry`), atomic swapchain refcounting + `sc->lock` teardown barrier, `VK_KHR_surface` `VK_NULL_HANDLE` guards, `libShengDrmSyncFix.so` AArch64 `wl_proxy_marshal_flags`/`wl_proxy_destroy` pre-destroy swapchain retirement barrier, KWin `showingDesktop` guard (`116ms` auto-exit on `plasmashell` kill), and bounded `start-sheng-gui.sh` D-Bus `Peer.Ping` deadlock watchdog (QA stress-verified: **180/180** rapid Kickoff + Show Desktop toggles with **0** crashes/Wayland errors, `0.13%` GUI cgroup static idle).
- **SM8550 WALT Mid-Core Scheduling & 8-Core Exposure**: Session-scoped `core_ctl` disable (`cpu3`/`cpu7`) exposes all 8 cores (`nproc=8`) while Linux runs (restoring stock Android battery policy on freeze/stop), and foreground `uclamp.min` (`28%`/`30%`) lifts Chrome/KWin off tiny A510 cores onto A715 mid cores just like Native Android.
- **Universal USB-C Dock Compatibility (`132/132` Verified), Dynamic External Display Engine & Conditional Desktop Windowing**:
  - Kernel-disassembly-verified (`msm_drm.ko`/`ps5169.ko`/`altmode-glink.ko`) `sheng-dp-guard.sh` (`0.00%` idle CPU, `debugfs_mounts=0`): full DPCD capability negotiation (`0000..0013`, `0060/0061/0090`, `0202..0206`, `0210..0217`, `0246`, `0400..040B`, `0500..050B`), dynamic SM8550 `widebus_mode=1` pixel-clock scaling (`min(675000, rate*lanes/6)` — full 4-lane direct 4K@60/2K@144 uncompressed or DSC alongside 2-lane USB3+DP docks), upstream Linux DRM OUI + USB VID:PID quirk database (`dock_quirks.conf`), smart DSC policy with self-learning blacklist rollback (`dock_learned_quirks.conf`), `DPCD 0x0246 bit5` no-Sink-CRC & branch-30bpp clean-lock validation, live SF-power-aware `match_content_frame_rate` lock guard, shared atomic debugfs lock, universal idle USB3 NIC U3 quiesce, and `batterysecret` PD `DR_SWAP` pause while DP is active.
  - Power-user CLI (`sheng-dock-ctl status|quirks|set|trial-dsc|reset-learned|retrain|modes|diag`) + **132/132** multi-dock host simulation test suite (`test_dock_compat.sh`).
  - Minimalist `ShengExtDisplay` v1.5 (Material Design 3 dynamic resolution & refresh-rate selector adapting to any 1080p/2K/4K/ultrawide monitor via `parentModeId=-1` native mode filtering, 4 display modes with `external_only` Display-0 failsafe + auto self-heal, Extend-mode Primary Display switcher, HWC hardware `SOLID_COLOR` brightness dim layer, MD3 & KDE Plasma 6 OSD, and **Conditional Android 16 Desktop Windowing** Quick Settings tile).
- **Hardware Peripherals & Audio**: Native `sheng-kbd-keepalive` (MiDevAuth mutual auth for Xiaomi Nanosic 8030 magnetic keyboard), 8KHz coalesced `sheng-input-mux` + `T88-2.4G` `fnmode=2` kernel `EVIOCSKEYCODE_V2` brightness remap + `#LINUX_KEY_LOCK`, PipeWire `512/48000` ↔ AAudio ring bridge (`0` underruns), and persistent TLS Wireless ADB.

---

## Verified Performance: Linux Chrome vs. Native Android Chrome (Same SM8550 Hardware)

Measured live on **Xiaomi Pad 6S Pro (`SM8550-AB`)** using identical local workloads (`anim_scroll`, `1080p60 H.264/AV1`, `idle`) and `simpleperf` hardware cycle counters:

| Workload & Metric | Before Optimization | **After (Linux Full-Stack + P0/P1)** | Native Android Chrome (`com.android.chrome`) | Result |
| :--- | ---: | ---: | ---: | :--- |
| **Smooth Scroll + CSS Anim FPS** | `51.4 FPS` | **`59.0 – 60.0 FPS`** | `59.8 FPS` | **Native parity (`+8.6 FPS`)** |
| **Scroll: Chrome GPU CPU / 4s Cycles** | `37.4%` / `2,131M` | **`16.9%` / `756M` (`-64.5%`)** | `31.6%` / `1,860M` | **2.5× fewer GPU CPU cycles than Native** |
| **Scroll: Renderer `Compositor` CPU / Wait** | `54.9%` / `4.1%` | **`29.6%` / `0.6%`** (`100%` A715 mid cores) | `36.3%` / `0.5%` | **Beats Native** |
| **Maximized Browser Scroll: KWin / L2 Total / GPU** | `32.8%` / `81.7%` / `12.0%` | **`5.15 – 7.30%` (`zfq0=0%`) / `42.0%` / `5.66%`** | `0%` / `83.8%` (120Hz) / `9.2%` | **5× SDM `DEVICE` overlays, KWin `-84%`** |
| **Maximized 1080p60 H.264: KWin / L2 Total / GPU** | `32.8%` / `84.2%` / `16.7 – 23.0%` | **`3.76%` (`zfq0=0%`) / `41.95%` / `7.06 – 7.61%`** | `0%` / `43.7%` / `0.0%` | **L2 CPU beats Native; GPU `-60%`** |
| **1080p60 H.264: Chrome GPU+VAAPI / `dmabuf` FDs** | `38.6%` / `231 FDs` | **`23.7%` / `106 FDs`** (`970/970` direct V4L2, `vk_blit=0`) | `62.3%` (`MediaCodec+hwcodec`) | **2.6× lower than Native, `-54%` FDs** |
| **1080p60 AV1 Direct Zero-Copy / FW Errors** | `258 FDs` / `15+` AV1 FW errors | **`122 FDs` (`1,065/1,065` direct, `0` drops, `0` errors)** | — | **16/16 YT/Bili + 4/4 Douyin `PSNR: inf`** |
| **Idle Browser (`about:blank`) Total CPU** | `144Hz HwcChoreo` spin | **`1.86%`** (`0Hz` static pause + debounce) | — | **Near-zero idle browser draw** |
| **Idle Browser rAF (Internal / External `external_only`)** | `144/120Hz` spin | **`9.06% @ 30Hz`** (LCD) / **`10.90%`** (Ext DP `1:4`) | — | **Zero DP retrains, smooth `60fps` video escape** |
| **Desktop Static Idle (`plasmashell` / `kwin` / host daemons)** | `3.1 – 4.2%` (`180/s`) / `4.2%` forks | **`0.00%` / `0.00%` / `0.00%`** (`30.00 Hz` LCD, `-6.8°C`) | — | **Zero idle spin** |

---

## Quick Start: Build From Scratch / 一键从零构建

```bash
# 1. Sync fresh LineageOS 23.2 + public upstream sheng manifest
git clone https://github.com/wangtong10086/xiaomi-pad-6s-pro-linux-workstation.git
mkdir -p lineage-23.2 && cd lineage-23.2
repo init -u https://github.com/LineageOS/android.git -b lineage-23.2 --git-lfs
mkdir -p .repo/local_manifests
cp ../xiaomi-pad-6s-pro-linux-workstation/manifests/sheng.xml .repo/local_manifests/sheng.xml
repo sync -c -j"$(nproc)" --force-sync --no-tags

# 2. Apply device/xiaomi/sheng and all 14 patch series (49 patches, idempotent)
../xiaomi-pad-6s-pro-linux-workstation/tools/apply-to-aosp.sh "$(pwd)"

# 3. Compile LineageOS 23.2 ROM (vanilla works cleanly; vendor/gapps auto-detected if present)
source build/envsetup.sh
lunch lineage_sheng-bp4a-userdebug
m bacon

# 4. Build & install all native Debian 13 + KDE Plasma 6 workstation components
sudo ../xiaomi-pad-6s-pro-linux-workstation/tools/build-linux-workstation.sh \
    --chroot /path/to/debian13-arm64-rootfs \
    --aosp-root "$(pwd)"
```

See [`docs/build-and-flash.md`](docs/build-and-flash.md) for the complete end-to-end guide including optional GApps/Magisk staging, Debian 13 rootfs bootstrapping, and safe SM8550 flashing rules.

---

## Repository Structure / 仓库目录结构

```text
.
├── device/xiaomi/sheng/                  # Complete Xiaomi Pad 6S Pro (sheng) LineageOS 23.2 device tree
│   ├── linux_desktop/                    # Bare-metal Debian + KDE Plasma 6 Wayland workstation components
│   │   ├── chrome_gpu/vaapi_iris3/       #   Qualcomm SM8550 Iris3 VA-API 1.22 driver (H.264/HEVC/VP9/AV1)
│   │   ├── chrome_gpu/                   #   GaneshVulkan Chrome wrapper & Qt6 Vulkan gpu_env.sh
│   │   ├── kwin_hwc/                     #   KWin 6.3 HWC multi-plane direct scanout + HW cursor backend
│   │   ├── vk_drm_layer/                 #   Turnip KGSL DRM layer, per-display UBWC Wayland WSI & wl_surface pre-destroy barrier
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
│   │   ├── dpfix/ & daemon/ & hotkey/    #   DPCD/OUI guard, dock_quirks.conf, sheng-dock-ctl CLI, 132-test matrix, daemon
│   │   └── wireless_adb/                 #   Persistent TLS Wireless ADB service
│   ├── init/ & scripts/                  # Boot, Magisk preseed orchestration, and init_boot patch helper
│   ├── preseed/                          # Open-source script templates ONLY (no personal DBs or 3rd-party binaries)
│   └── overlay/ sepolicy/ configs/ ...   # Device overlays, SELinux policies, audio/media configs, stylus support
├── packages/modules/Virtualization/      # Full modified VmTerminalApp (multi-plane HWC JNI, adaptive pacing, AAudio)
├── patches/                              # Clean `git format-patch` series for ALL 14 modified repos (49 patches, 14/14 verified)
│   ├── packages_modules_Virtualization/  #   18 patches (HWC direct scanout, AAudio, P0/P1 focus debounce & zero-spin pacing)
│   ├── frameworks_base/                  #    6 patches (Nanosic keyboard shortcuts, Win+1..9 taskbar, Win+` OS switch, Win+Space, PiP)
│   ├── device_xiaomi_sm8550-common/      #    5 patches (tablet UDFPS guard, 144Hz SurfaceFlinger tuning, Settings overlay)
│   ├── build_soong/                      #    5 patches (override_module namespace guard, rustc_wrapper stack limits)
│   ├── packages_apps_Launcher3/          #    4 patches (Win+1..9 launchTaskbarApp, 2D Recents grid, nullable projection)
│   ├── device_xiaomi_sheng-kernel/       #    2 patches (Android 16 Bionic UAPI header compatibility)
│   ├── vendor_xiaomi_sheng/              #    2 patches (camera motiontuning XML fix, LineageOS 23.2 vendor makefiles)
│   ├── external_mesa3d/                  #    1 patch  (Turnip KGSL WSI)
│   ├── external_rust_android-crates-io/  #    1 patch  (half crate rustc 1.88-dev ICE fix)
│   ├── device_qcom_sepolicy/             #    1 patch  (duplicate /data/nfc removal)
│   ├── device_qcom_sepolicy_vndr_sm8550/ #    1 patch  (Gunyah AVF neverallow fix)
│   ├── vendor_lineage/                   #    1 patch  (VmTerminalApp EPPE allowlist)
│   ├── system_sepolicy/                  #    1 patch  (vmlauncher_app audio services)
│   └── system_core/                      #    1 patch  (hosts telemetry null-route)
├── manifests/sheng.xml                   # Public upstream LineageOS 23.2 local manifest
├── tools/                                # Automation scripts (`apply-to-aosp.sh`, `build-linux-workstation.sh`, `adb-pad`)
└── docs/                                 # Architecture, from-scratch build & flash guide, patch matrix, verified status
```

---

## Documentation / 详细文档

- [Build & Flash From Scratch Guide](docs/build-and-flash.md)
- [Upstream Base & 14-Repo Patch Matrix](docs/branch-map.md)
- [Architecture & Dual-Mode Workstation Design](docs/architecture.md)
- [Root & Integrity Architecture (Template Guide)](docs/integrity-and-root.md)
- [Verified Feature & Benchmark Status](docs/PROJECT_STATUS.md)
- [Preseed Staging Instructions (No Secrets / No 3rd-Party Binaries)](device/xiaomi/sheng/preseed/README.md)

---

## Security & Privacy Notice / 安全声明

- This repository ships **source code, patches, and open-source configuration templates only**.
- **Zero** private keys, `keybox.xml`, personal `magisk.db`, personal `custom.pif.prop`, device serials, LAN IPs, OEM proprietary blobs, or third-party closed-source APKs/binaries are included.
- All runtime services keep **SELinux Enforcing** (`0` permissive domains) and `debugfs` unmounted (`0` mounts).

## License

Original source code and modifications in this repository are released under the **Apache License 2.0** (see [`LICENSE`](LICENSE)), except where individual components retain their upstream open-source licenses (e.g., KDE/KWin LGPL/GPL headers, Bubblewrap LGPL-2.0+, Mesa MIT).
