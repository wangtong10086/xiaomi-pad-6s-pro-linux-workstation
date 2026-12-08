# Shared Source Repository & Branch Map (`sheng` vs `pudding`)

Updated: 2026-11-28 (post-split verified baseline)

The Pad workspace shares `${AOSP_ROOT}` via the symlink `${WORKSPACE_ROOT}/source` to avoid duplicating ~100+ GiB of AOSP/LineageOS source. Pad-specific repositories are registered in `.repo/local_manifests/sheng.xml` and managed via [`bin/repo-profile`](../bin/repo-profile).

## 1. Pad-Only Repositories (12 Repos)

### A. 8 Local-Manifest Repos (`.repo/local_manifests/sheng.xml`)

Registered with `github` remote and local remote (`fetch="file://${AOSP_ROOT}"`) for `MIUISuperMarket` and `TouchService`:

| Repository | Checked Out | `sheng` HEAD | `xiaomi17` | Notes |
| --- | --- | --- | --- | --- |
| `device/xiaomi/sheng` | `sheng` | `26b2d79` | *(deleted)* | Cleanup commit on `sheng` (removed duplicate `preseed/Magisk.apk`, dead `preseed/Android.bp`, `module.prop.orig`, updated `patch_init_boot_magisk.sh` & `README.md`); `lineage-24.0` kept |
| `device/xiaomi/sheng-kernel` | `sheng` | `d2a1931` | *(deleted)* | Prebuilt GKI 5.15 kernel (`Image`), DTBs/DTBO, vendor ramdisk modules; `lineage-21` kept |
| `device/xiaomi/sm8550-common` | `sheng` | `8d08d5d` | *(deleted)* | Common SM8550 device tree, SurfaceFlinger/thermal/swappiness props, `SettingsOverlayCommon`; `lineage-23.2` kept |
| `vendor/xiaomi/sheng` | `sheng` | `78f5dca` | *(deleted)* | HyperOS 2.0 (`OS2.0.211.0.VNXCNXM`) proprietary blobs & split LineageOS 23.2 makefiles (`Android.bp`, `Android.mk`, `BoardConfigVendor.mk`, `sheng-vendor.mk`); `lineage-21` kept |
| `vendor/xiaomi/sm8550-common` | `lineage-23.2` | `0c91402` *(upstream)* | — | Clean upstream TheMuppets SM8550 common proprietary blobs |
| `hardware/xiaomi` | `lineage-23.2` | `f71c682` *(upstream)* | — | Clean upstream LineageOS Xiaomi hardware HALs |
| `packages/apps/MIUISuperMarket` | `sheng` | `c15ed31` | *(deleted)* | Local prebuilt Xiaomi App Store (`FEAT-08`, local remote in `sheng.xml`) |
| `packages/apps/TouchService` | `sheng` | `a8aae4b` | *(deleted)* | Local prebuilt Xiaomi Touch/Stylus service (`FEAT-08`, local remote in `sheng.xml`) |

### B. 4 AOSP/Lineage Manifest Repos (Pad-Only Commits Separated from `xiaomi17`)

Each carries safety tag `backup/pre-split-20261128`, keeps Pad commits on branch **`sheng`**, and resets `xiaomi17` to pure upstream (0 Pad commits on `xiaomi17`):

| Repository | Checked Out | `sheng` HEAD | `xiaomi17` HEAD | `backup/pre-split-20261128` | Pad Commits on `sheng` |
| --- | --- | --- | --- | --- | --- |
| `packages/modules/Virtualization` | `sheng` | `0c92caf` | `b00eb10` | `0c92caf` | 10 `sheng` commits (`TerminalApp` Wayland HWC, AAudio ring, on-demand Linux lifecycle, adaptive refresh) |
| `device/qcom/sepolicy_vndr/sm8550` | `sheng` | `f9c9df3` | `db30294` | `f9c9df3` | `kalama` Gunyah AVF neverallow fix |
| `device/qcom/sepolicy` | `sheng` | `b5227e7` | `d903f8e` | `b5227e7` | Duplicate `/data/nfc` entry removal |
| `external/mesa3d` | `sheng` | `9edb761` | `d4b6f1e` | `9edb761` | Turnip/KGSL `VK_KHR_display` + WSI for `sheng` Linux desktop (`xiaomi17` reset to `android-16.0.0_r4`) |

## 2. Clean Mixed Manifest Repositories (6 Repos — Switched via `bin/repo-profile`)

Each carries safety tag `backup/pre-split-20261128` and cleanly separated `sheng` vs `xiaomi17` branches. Default checked-out branch stays `xiaomi17` so `pudding` remains ready to build; run `${WORKSPACE_ROOT}/bin/repo-profile switch sheng` before full `sheng` builds (and `switch xiaomi17` afterward):

| Repository | Checked Out | `sheng` HEAD | `xiaomi17` HEAD | `backup/pre-split-20261128` | Separation Notes |
| --- | --- | --- | --- | --- | --- |
| `packages/apps/Launcher3` | `xiaomi17` | `c11edb6` | `a47df5a` | `a47df5a` | `sheng`: 4 commits (`13bb7d4..c11edb6`, Win+1..9 `launchTaskbarApp`, 2D recents grid, taskbar AIDL stub & nullable projection); `xiaomi17` retains `a47df5a` until `frameworks/base` `f411ff650` (`ILauncherProxy.aidl:172`) is split so `pudding` stays buildable |
| `vendor/lineage` | `xiaomi17` | `060c895` | `cc70e8d` | `767c453` | `sheng`: EPPE allowlist for `VmTerminalApp` & `virtualizationservice`; `xiaomi17`: `pudding` captive portal only |
| `system/sepolicy` | `xiaomi17` | `756fb2d` | `4a47489` | `40f0994` | `sheng`: allow `vmlauncher_app` `audioserver`/`mediametrics`; `xiaomi17`: 7 `pudding` commits only (dropped `40f0994`) |
| `system/core` | `xiaomi17` | `ae58b1a` | `4393cd8` | `97dead4` | `sheng`: `rootdir/etc/hosts` null-routing 22 Xiaomi telemetry domains (`FEAT-09`); `xiaomi17`: rebased 40 `pudding` commits only |
| `build/soong` | `xiaomi17` | `0ae53a5` | `4434d14` | `4434d14` | `sheng`: 5 Pad/shared commits (`override_module` namespace guard + `rustc_wrapper` stack limit); `xiaomi17`: 10 `pudding` + shared commits |
| `external/rust/android-crates-io` | `xiaomi17` | `1bfaf771` | `898160ba` | `898160ba` | `sheng`: shared `half` rustc 1.88-dev ICE workaround; `xiaomi17`: `pudding` baseline + shared `half` fix |

## 3. Deferred Dirty Mixed Repositories (3 Repos — DO NOT TOUCH)

These repositories currently hold active uncommitted `pudding` WIP on branch `xiaomi17`. `bin/repo-profile` NEVER touches them; separation is deferred until `pudding` WIP is committed:

| Repository | Current Branch / HEAD | Dirty Count | Pad / Shared Commits Currently Mixed on `xiaomi17` |
| --- | --- | ---: | --- |
| `frameworks/base` | `xiaomi17` (`ec8d20e5e`) | 23 | 5 Pad/tablet commits: `24899ca99` (Win+S, F3 mute, kbd LED), `f411ff650` (Win+1..9 `launchTaskbarApp` AIDL/PWM/TaskbarDelegate), `54f6d91fa` (Win+\` OS switch & `#LINUX_KEY_LOCK` bypass), `9b1189327` (WMShell PiP display layout), `9c187bef2` (bypass `AppEnvironment` when disabled) |
| `frameworks/av` | `xiaomi17` (`7a2b3f6`) | 3 | Net-reverted tablet camera churn (`da2e58e` + `f7c7e25`), `da226fe` (MPEG2TSWriter duplicate EOS) |
| `packages/providers/TelephonyProvider` | `xiaomi17` (`b803f4f`) | 1 | Shared `49a84dd` (bypass SMS/MMS hooks when `AppEnvironmentMode` disabled) |
