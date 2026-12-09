# Upstream Base & Patch Matrix (`sheng` / LineageOS 23.2)

This document lists every repository required to build **Xiaomi Pad 6S Pro 12.4 (`sheng` / `SM8550-AB`)** from a clean **LineageOS 23.2 (Android 16)** checkout.

All device-tree syncing and patch application is automated by [`tools/apply-to-aosp.sh`](../tools/apply-to-aosp.sh):

```bash
cp manifests/sheng.xml <AOSP_ROOT>/.repo/local_manifests/sheng.xml
cd <AOSP_ROOT> && repo sync -c -j"$(nproc)" --force-sync --no-tags
./tools/apply-to-aosp.sh --dry-run <AOSP_ROOT>   # verify clean-apply (0 mutations)
./tools/apply-to-aosp.sh <AOSP_ROOT>             # sync device/xiaomi/sheng + apply all 14 patch series
```

---

## 1. Local Manifest & Device Repositories

| AOSP Path | Source / Upstream Repository | Base Branch | Notes |
| --- | --- | --- | --- |
| `device/xiaomi/sheng` | **This repository** (`device/xiaomi/sheng/`) | `main` | Copied into `<AOSP_ROOT>` by `tools/apply-to-aosp.sh` (preserves user-staged files under `preseed/staged/`). |
| `device/xiaomi/sm8550-common` | `LineageOS/android_device_xiaomi_sm8550-common` | `lineage-23.2` | Added via `manifests/sheng.xml`; 5 patches in `patches/device_xiaomi_sm8550-common/`. |
| `hardware/xiaomi` | `LineageOS/android_hardware_xiaomi` | `lineage-23.2` | Added via `manifests/sheng.xml`; clean upstream (0 patches). |
| `vendor/xiaomi/sm8550-common` | `TheMuppets/proprietary_vendor_xiaomi_sm8550-common` | `lineage-23.2` | Added via `manifests/sheng.xml`; clean upstream (0 patches). |
| `device/xiaomi/sheng-kernel` | `Xiaomi-sheng/device_xiaomi_sheng-kernel` | `lineage-21` | Added via `manifests/sheng.xml`; 2 kernel-header compatibility patches in `patches/device_xiaomi_sheng-kernel/`. |
| `vendor/xiaomi/sheng` | `Xiaomi-sheng/vendor_xiaomi_sheng` | `lineage-21` | Added via `manifests/sheng.xml`; 2 LineageOS 23.2 makefile/XML compatibility patches in `patches/vendor_xiaomi_sheng/`. |

---

## 2. Complete 14-Repository Patch Matrix (49 Patches)

Every directory under `patches/` is mapped explicitly in `tools/apply-to-aosp.sh` and verified **14/14 clean-apply** against its upstream LineageOS 23.2 / `lineage-21` / `android-16.0.0_r4` base:

| Patch Directory | AOSP Target Path | Upstream Repository | Upstream Base | Patches | Summary |
| --- | --- | --- | --- | ---: | --- |
| `patches/build_soong` | `build/soong` | `LineageOS/android_build_soong` | `lineage-23.2` | 5 | Guard `override_module` against un-exported device namespaces; raise `rustc_wrapper` `RUST_MIN_STACK` & `ulimit -s unlimited` for large Rust crates. |
| `patches/device_qcom_sepolicy` | `device/qcom/sepolicy` | `LineageOS/android_device_qcom_sepolicy` | `lineage-23.2` | 1 | Remove duplicate `/data/nfc` file_contexts entry conflicting on Android 16. |
| `patches/device_qcom_sepolicy_vndr_sm8550` | `device/qcom/sepolicy_vndr/sm8550` | `LineageOS/android_device_qcom_sepolicy_vndr` | `lineage-23.2-caf-sm8550` | 1 | Drop obsolete `vendor_qvirtmgr` Gunyah rule that violates Android 16 AVF neverallow. |
| `patches/device_xiaomi_sheng-kernel` | `device/xiaomi/sheng-kernel` | `Xiaomi-sheng/device_xiaomi_sheng-kernel` | `lineage-21` | 2 | Fix UAPI kernel-header collisions (`struct sched_param` & `bits/epoll_event.h`) for Android 16 Bionic headers. |
| `patches/device_xiaomi_sm8550-common` | `device/xiaomi/sm8550-common` | `LineageOS/android_device_xiaomi_sm8550-common` | `lineage-23.2` | 5 | Guard `libudfpshandler` & drop hardcoded UDFPS props (tablet has side capacitive FP); tune 144 Hz SurfaceFlinger durations/auto-latch & swappiness; clean `SettingsOverlayCommon`. |
| `patches/external_mesa3d` | `external/mesa3d` | `AOSP platform/external/mesa3d` | `android-16.0.0_r4` | 1 | Allow `VK_KHR_display` and enable WSI presentation on Turnip/KGSL for the Linux workstation. |
| `patches/external_rust_android-crates-io` | `external/rust/android-crates-io` | `AOSP platform/external/rust/android-crates-io` | `android-16.0.0_r4` | 1 | Replace `f32::from` in `half` crate with cast to avoid `rustc 1.88-dev` ICE during build. |
| `patches/frameworks_base` | `frameworks/base` | `LineageOS/android_frameworks_base` | `lineage-23.2` | 6 | Pad-only physical keyboard & windowing enhancements: `Win+S`, Nanosic `F3` mic-mute LED / `F4` DND / `F5` / `F12` lock, `Win+1..9` `launchTaskbarApp`, WMShell `PipDisplayLayoutState` sync, `Win+\`` OS switch & `#LINUX_KEY_LOCK` bypass, `Win+Space` language switch. |
| `patches/packages_apps_Launcher3` | `packages/apps/Launcher3` | `LineageOS/android_packages_apps_Launcher3` | `lineage-23.2` | 4 | Implement `launchTaskbarApp` (`Win+1..9`), 2D grid arrow navigation in Recents on external displays, nullable `SearchIndexablesProvider` projections, and taskbar AIDL stub filtering. |
| `patches/packages_modules_Virtualization` | `packages/modules/Virtualization` | `LineageOS/android_packages_modules_Virtualization` | `lineage-23.2` | 18 | Full `VmTerminalApp` bare-metal Linux workstation host: local Debian chroot routing, zero-copy multi-plane SDM HWC (`SurfaceControl` + HW cursor + release-fence cleanup), AAudio ring bridge, on-demand start/shutdown, 600 ms focus-loss debounce & `external_only` Display-0 suppression, and input-driven `144/60/30 Hz` HWC pacing without Choreographer spin. |
| `patches/system_core` | `system/core` | `LineageOS/android_system_core` | `lineage-23.2` | 1 | Null-route 22 Xiaomi telemetry domains in `/system/etc/hosts`. |
| `patches/system_sepolicy` | `system/sepolicy` | `LineageOS/android_system_sepolicy` | `lineage-23.2` | 1 | Allow `vmlauncher_app` (`VmTerminalApp`) to find `audioserver` and `mediametrics` services under SELinux Enforcing. |
| `patches/vendor_lineage` | `vendor/lineage` | `LineageOS/android_vendor_lineage` | `lineage-23.2` | 1 | Add `VmTerminalApp` and `virtualizationservice` to LineageOS EPPE allowlist. |
| `patches/vendor_xiaomi_sheng` | `vendor/xiaomi/sheng` | `Xiaomi-sheng/vendor_xiaomi_sheng` | `lineage-21` | 2 | Fix XML syntax in camera `motiontuning` files and regenerate split LineageOS 23.2 vendor makefiles (`Android.bp`, `Android.mk`, `BoardConfigVendor.mk`, `sheng-vendor.mk`) matching `sm8550-common`. |

---

## 3. Optional Local Repositories (Auto-Detected, Not Required)

These repositories are **not** listed in `manifests/sheng.xml` and are **not** required for vanilla LineageOS 23.2 builds. If you place them in your AOSP tree, `lineage_sheng.mk` and `device.mk` auto-detect them automatically:

| Optional AOSP Path | Detection Guard | Purpose |
| --- | --- | --- |
| `vendor/gapps` | `lineage_sheng.mk`: `vendor/gapps/arm64/arm64-vendor.mk` | MindTheGapps 16.0 integration (skipped cleanly for vanilla builds). |
| `packages/apps/MIUISuperMarket` | `device.mk`: `packages/apps/MIUISuperMarket/Android.bp` | Optional locally extracted Xiaomi App Store APK + privapp permissions. |
| `packages/apps/TouchService` | `device.mk`: `packages/apps/TouchService/Android.bp` | Optional locally extracted Xiaomi Touch/Stylus service APK, privapp permissions, and stylus JSON configs. |
