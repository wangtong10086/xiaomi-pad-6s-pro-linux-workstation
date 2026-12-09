# Build & Flash From Scratch — Xiaomi Pad 6S Pro 12.4 (`sheng`)

This guide walks through building **LineageOS 23.2 (Android 16)** and the **bare-metal Debian 13 + KDE Plasma 6 Linux Workstation** for the **Xiaomi Pad 6S Pro 12.4 (`sheng` / `SM8550-AB`)** completely from scratch on a fresh Linux build host.

All device ADB commands below use [`tools/adb-pad`](../tools/adb-pad) (which honors `ADB_SERIAL` when multiple devices are attached, or falls back to `adb` directly).

---

## 1. Prerequisites

### Build Host

- **OS**: 64-bit Linux (Ubuntu 22.04/24.04 or Debian 12/13 recommended)
- **RAM**: `>= 32 GiB` (or `16 GiB` + `>= 32 GiB` swap)
- **Disk**: `>= 300 GiB` free space (LineageOS 23.2 checkout + build outputs)
- **Tools**: `git`, `git-lfs`, `repo`, `rsync`, `curl`, `python3`, `unzip`, `debootstrap` / `qemu-user-static` (optional, for host-side arm64 Debian rootfs assembly), and Android SDK Platform-Tools `>= 34.0.5` (`adb`, `fastboot`).

### Device Baseline

- **Hardware**: Xiaomi Pad 6S Pro 12.4 (`sheng`, models `24018RPACC` / `24018RPACG`) with an **unlocked bootloader**.
- **Stock Firmware Baseline**: HyperOS 2.0 **`OS2.0.211.0.VNXCNXM`** (`NX` = `sheng`; never flash `NA` Xiaomi 14 Ultra phone firmware).

---

## 2. Step 1 — Sync Fresh LineageOS 23.2 + Local Manifest

Clone this repository and initialize a fresh LineageOS 23.2 source tree:

```bash
# 1. Clone this repository
git clone https://github.com/wangtong10086/xiaomi-pad-6s-pro-linux-workstation.git
export SHENG_REPO="$(pwd)/xiaomi-pad-6s-pro-linux-workstation"

# 2. Initialize LineageOS 23.2 (Android 16)
mkdir -p lineage-23.2 && cd lineage-23.2
export AOSP_ROOT="$(pwd)"
repo init -u https://github.com/LineageOS/android.git -b lineage-23.2 --git-lfs

# 3. Install the sheng local manifest (public upstream GitHub repos only)
mkdir -p .repo/local_manifests
cp "${SHENG_REPO}/manifests/sheng.xml" .repo/local_manifests/sheng.xml

# 4. Sync all repositories
repo sync -c -j"$(nproc)" --force-sync --no-tags
```

`manifests/sheng.xml` pulls the 5 public upstream dependency trees:
- `LineageOS/android_device_xiaomi_sm8550-common` (`lineage-23.2`)
- `LineageOS/android_hardware_xiaomi` (`lineage-23.2`)
- `TheMuppets/proprietary_vendor_xiaomi_sm8550-common` (`lineage-23.2`)
- `Xiaomi-sheng/device_xiaomi_sheng-kernel` (`lineage-21`)
- `Xiaomi-sheng/vendor_xiaomi_sheng` (`lineage-21`)

---

## 3. Step 2 — Apply Device Tree & 14-Repo Patch Series

Run the automated integration script to install `device/xiaomi/sheng/` and apply all **49 patches across 14 repositories** (including LineageOS 23.2 compatibility patches for `device/xiaomi/sheng-kernel` and `vendor/xiaomi/sheng`):

```bash
# Optional: verify clean-apply across all 14 repos without modifying the tree
"${SHENG_REPO}/tools/apply-to-aosp.sh" --dry-run "${AOSP_ROOT}"

# Apply device/xiaomi/sheng and all 14 patch series (idempotent — safe to re-run)
"${SHENG_REPO}/tools/apply-to-aosp.sh" "${AOSP_ROOT}"
```

Useful flags:
- `--dry-run` / `--check`: zero-mutation cumulative clean-apply verification across all 14 repos.
- `--skip-vendor` / `--skip-kernel`: skip `vendor/xiaomi/sheng` or `device/xiaomi/sheng-kernel` patches if you maintain your own vendor/kernel tree.
- Re-running `apply-to-aosp.sh` detects already-applied commits by `Change-Id` and exact commit subject, and preserves any user-placed files under `device/xiaomi/sheng/preseed/staged/`.

See [`docs/branch-map.md`](branch-map.md) for the complete 14-repository upstream base & patch matrix.

---

## 4. Step 3 — Optional Add-Ons (Auto-Detected)

A vanilla LineageOS 23.2 build compiles cleanly with **zero** extra add-ons. Optional components are auto-detected by `lineage_sheng.mk` and `device.mk` when present:

### A. Optional GApps (MindTheGapps 16.0)

`lineage_sheng.mk` automatically includes MindTheGapps if `vendor/gapps/arm64/arm64-vendor.mk` exists; otherwise it builds vanilla LineageOS cleanly:

```bash
# Optional: clone MindTheGapps 16.0 (arm64) into vendor/gapps
git clone https://gitlab.com/MindTheGapps/vendor_gapps.git -b baklava vendor/gapps
```

### B. Optional Stock `OS2.0.211.0.VNXCNXM` Blob Refresh & Xiaomi Apps

- `vendor/xiaomi/sheng` is already fetched by `manifests/sheng.xml` and updated for LineageOS 23.2 by `patches/vendor_xiaomi_sheng/`. If you wish to re-extract blobs from your own HyperOS `OS2.0.211.0.VNXCNXM` image dump, run `device/xiaomi/sheng/extract-files.py`.
- Optional local Xiaomi apps (`packages/apps/MIUISuperMarket` and `packages/apps/TouchService`) are automatically included when their `Android.bp` exists and cleanly skipped when absent.

### C. Optional Magisk & Preseed Staging

- This repository intentionally ships **open-source templates only** under `device/xiaomi/sheng/preseed/staged/`.
- To bundle Magisk (installed as a user app on first boot — never `/product/app`) and optional root/integrity modules, place your own `Magisk.apk` and module payloads under `${AOSP_ROOT}/device/xiaomi/sheng/preseed/staged/` following [`device/xiaomi/sheng/preseed/README.md`](../device/xiaomi/sheng/preseed/README.md).
- To host-patch `init_boot.img` with Magisk v31.1 (`BOOTMODE=true`, `KEEPVERITY=true`, `KEEPFORCEENCRYPT=true`, `PREINITDEVICE=metadata`):
  ```bash
  "${AOSP_ROOT}/device/xiaomi/sheng/scripts/patch_init_boot_magisk.sh" \
      "${AOSP_ROOT}/out/target/product/sheng/init_boot.img" \
      "${AOSP_ROOT}/out/target/product/sheng/init_boot_magisk.img" \
      "${AOSP_ROOT}/device/xiaomi/sheng/preseed/staged/Magisk.apk"
  ```

---

## 5. Step 4 — Build LineageOS 23.2 (`sheng`)

```bash
cd "${AOSP_ROOT}"
source build/envsetup.sh
lunch lineage_sheng-bp4a-userdebug

# Full flashable ROM zip + partition images
m bacon
```

Build artifacts land under `${AOSP_ROOT}/out/target/product/sheng/`.

### Incremental Module Builds (Daily Development Loop)

```bash
# Wayland HWC Linux Workstation host app
m VmTerminalApp

# External Display v1.5 UI, helpers & Win+P hotkey daemon
m ShengExtDisplay sheng_extdisplay_helper sheng_sysctrl_helper sheng-winp-hotkey

# 144Hz..30Hz Refresh Rate Settings RRO overlays
m SettingsOverlayCommon SettingsOverlaySheng

# Boot/preseed orchestration scripts
m preseed_magisk_modules.sh apply_privacy_policy.sh init.device.rc
```

### Incremental ADB Deployment (`userdebug`)

```bash
ADB="${SHENG_REPO}/tools/adb-pad"
# Optional when multiple devices are connected:
# export ADB_SERIAL=<your-device-serial>

$ADB root && $ADB remount

# Example: push updated preseed script
$ADB push "${AOSP_ROOT}/device/xiaomi/sheng/init/preseed_magisk_modules.sh" /system/bin/preseed_magisk_modules.sh
$ADB shell "chown 0:0 /system/bin/preseed_magisk_modules.sh && chmod 0755 /system/bin/preseed_magisk_modules.sh && chcon u:object_r:system_file:s0 /system/bin/preseed_magisk_modules.sh"

# Example: push Settings RRO overlays
OUT_PROD="${AOSP_ROOT}/out/target/product/sheng"
$ADB push "${OUT_PROD}/vendor/overlay/SettingsOverlayCommon.apk" /vendor/overlay/SettingsOverlayCommon.apk
$ADB push "${OUT_PROD}/vendor/overlay/SettingsOverlaySheng.apk" /vendor/overlay/SettingsOverlaySheng.apk
$ADB shell "chown 0:0 /vendor/overlay/SettingsOverlayCommon.apk /vendor/overlay/SettingsOverlaySheng.apk && chmod 0644 /vendor/overlay/SettingsOverlayCommon.apk /vendor/overlay/SettingsOverlaySheng.apk && chcon u:object_r:vendor_overlay_file:s0 /vendor/overlay/SettingsOverlayCommon.apk /vendor/overlay/SettingsOverlaySheng.apk"

$ADB reboot
```

If `adbd` ever drops out of `uid=0` while late `ro.debuggable=0` is active (e.g., when running the integrity stack), restore root ADB over USB via Magisk `su`:

```bash
$ADB shell "su -c 'resetprop -n ro.debuggable 1; setprop service.adb.root 1; setprop ctl.restart adbd'"
```

---

## 6. Step 5 — Safe SM8550 Partition Backup & Flashing

### Direct-Stream Critical Partition Backup (Before First Flash)

Always stream critical partitions directly to your host PC (never stage them in recovery `/tmp` tmpfs):

```bash
ADB="${SHENG_REPO}/tools/adb-pad"
BACKUP_DIR="./sheng-partition-backup"
mkdir -p "${BACKUP_DIR}"
for part in persist boot_a boot_b init_boot_a init_boot_b vendor_boot_a vendor_boot_b dtbo_a dtbo_b vbmeta_a vbmeta_b modemst1 modemst2 fsg fsc; do
    $ADB exec-out "dd if=/dev/block/by-name/${part} 2>/dev/null" > "${BACKUP_DIR}/${part}.img"
done
```

### Flashing Recovery & ROM (`SM8550` / `sheng`)

```bash
# If multiple devices are attached, use: FB="fastboot -s <your-serial>"
FB="fastboot"
OUT_PROD="${AOSP_ROOT}/out/target/product/sheng"

# 1. Verify bootloader unlock state & active slot
$FB getvar unlocked        # must return: unlocked: yes
$FB getvar current-slot    # a or b

# 2. Flash recovery to dedicated slots (SM8550 ABL rejects 'fastboot boot')
$FB flash recovery_a "${OUT_PROD}/recovery.img"
$FB flash recovery_b "${OUT_PROD}/recovery.img"
$FB reboot recovery
```

- **Pathway A — Recovery Sideload (Recommended for Full ROM Zips)**:
  1. In Lineage Recovery: **Factory Reset -> Format data/factory reset** (mandatory when switching between HyperOS and LineageOS due to FBE v2 KeyMint key separation).
  2. Select **Apply Update -> Apply from ADB**.
  3. Run `${SHENG_REPO}/tools/adb-pad sideload "${OUT_PROD}"/lineage-23.2-*-sheng.zip`.
  4. If using Magisk, flash your patched `init_boot_magisk.img` in bootloader fastboot (`$FB flash init_boot_a init_boot_magisk.img && $FB flash init_boot_b init_boot_magisk.img`), then reboot.

- **Pathway B — Userspace `fastbootd` (Dynamic Partitions Inside `super`)**:
  ```bash
  $FB reboot fastboot
  $FB getvar is-userspace                                       # must return: yes
  $FB snapshot-update cancel
  $FB flash --disable-verity --disable-verification vbmeta "${OUT_PROD}/vbmeta.img"
  # If resizing super from stock HyperOS, remove unused mi_ext_a/b first:
  # $FB delete-logical-partition mi_ext_a && $FB delete-logical-partition mi_ext_b
  $FB flash system "${OUT_PROD}/system.img"
  $FB flash system_ext "${OUT_PROD}/system_ext.img"
  $FB flash product "${OUT_PROD}/product.img"
  $FB reboot
  ```
  *(Note: Full `super.img` is flashed in bootloader fastboot; individual logical partitions `system`, `system_ext`, `product`, `vendor`, `odm` can ONLY be flashed in userspace `fastbootd`.)*

- **Bootloop Recovery (Clear Stale BCB in `misc`)**:
  ```bash
  $FB erase misc && $FB set_active a && $FB reboot
  ```

### Hard Flashing Safety Bans (`SM8550`)

1. **NEVER wipe or format `/persist`**: Permanently destroys factory Wi-Fi/BT MAC addresses, sensor calibration, and Widevine L1 keys.
2. **NEVER run `flash_all_lock.*` or `fastboot oem lock`**: Re-locking the bootloader on China hardware (`24018RPACC`) with non-CN or custom images causes an unrecoverable cross-region brick.
3. **NEVER downgrade below `CURRENT_ANTI_VER`**: On SM8550, `fastboot getvar anti` returns `Unknown variable`, yet XBL/ABL still enforces QFPROM anti-rollback — always verify `grep CURRENT_ANTI_VER flash_all.sh` before flashing stock firmware. EDL 9008 recovery on SM8550 requires Xiaomi server RSA authentication (Mi Auth).
4. **NEVER roll back from LineageOS to HyperOS with `flash_all_except_data_storage.sh`**: Incompatible FBE v2 keys cause an immediate decryption RescueParty bootloop; always use `flash_all.sh` (which wipes userdata while preserving the unlocked bootloader).

---

## 7. Step 6 — Debian 13 + KDE Plasma 6 Rootfs & Native Linux Components

The bare-metal Linux workstation runs from an ext4 image loop-mounted by `preseed_magisk_modules.sh` at `/mnt/deb_root` (stored at `/data/user/0/com.android.virtualization.terminal/files/linux/root_part`).

### A. Bootstrap a Debian 13 (`trixie`) arm64 Rootfs

On a Linux host (with `debootstrap` and `qemu-user-static` / `binfmt-support`):

```bash
# 1. Create a 24 GiB sparse ext4 rootfs image (adjust size as desired)
truncate -s 24G root_part
mkfs.ext4 -F -L sheng-debian root_part
mkdir -p ./deb_root
sudo mount -o loop root_part ./deb_root

# 2. Bootstrap Debian 13 (trixie) arm64
sudo debootstrap --arch=arm64 trixie ./deb_root https://deb.debian.org/debian

# 3. Install KDE Plasma 6 Wayland desktop, Mesa Turnip Vulkan, PipeWire, and base tools
sudo chroot ./deb_root /bin/bash -c '
  apt-get update && apt-get install -y \
    kde-plasma-desktop plasma-workspace-wayland kwin-wayland \
    pipewire pipewire-pulse wireplumber mesa-vulkan-drivers vulkan-tools \
    dbus polkitd xwayland kitty fonts-noto-cjk locales sudo curl
  useradd -m -u 1000 -g 100 -s /bin/bash droid
  usermod -aG sudo,video,render,audio,input droid
'
```

### B. Install Build Dependencies & Extract Debian `kwin` Source Tree

```bash
# Print the exact Debian 13 apt build-dependency command
"${SHENG_REPO}/tools/build-linux-workstation.sh" --print-deps
```

Install those packages inside `./deb_root`, enable `deb-src` in `/etc/apt/sources.list.d/debian.sources`, and extract Debian's `kwin` source tree to `/tmp/kwin-src/src_tree` inside the chroot (required for KWin internal headers used by `kwin_wayland_sheng`).

### C. Build & Install All Native Linux Workstation Components

`tools/build-linux-workstation.sh` compiles and installs all 7 native Debian arm64 C/C++/CMake components (`vaapi_iris3`, `vk_drm_layer`, `kwin_hwc`, `sheng_nightlight`, `input_mux`, `pipewire_aaudio`, `bwrap`) plus runtime wrappers & D-Bus/polkit configs, and cross-compiles the Android Bionic `kbd_keepalive` daemon:

```bash
# Preview exact commands without executing
"${SHENG_REPO}/tools/build-linux-workstation.sh" --dry-run --chroot ./deb_root --aosp-root "${AOSP_ROOT}"

# Build & install all Debian 13 arm64 components inside the chroot (and stage copies for /data/adb/sheng_boot/bin/)
sudo "${SHENG_REPO}/tools/build-linux-workstation.sh" \
    --chroot ./deb_root \
    --kwin-src /tmp/kwin-src/src_tree \
    --divert-bwrap \
    --stage-dir ./sheng_boot_bin

# Cross-compile the Android Bionic Nanosic 8030 keyboard keepalive daemon on the AOSP host
"${SHENG_REPO}/tools/build-linux-workstation.sh" \
    --only kbd_keepalive \
    --aosp-root "${AOSP_ROOT}" \
    --stage-dir ./sheng_boot_bin
```

### D. Deploy Rootfs & Staged Artifacts to the Tablet

```bash
sudo umount ./deb_root

ADB="${SHENG_REPO}/tools/adb-pad"
$ADB root

# 1. Push the Debian 13 ext4 rootfs image
$ADB shell "mkdir -p /data/user/0/com.android.virtualization.terminal/files/linux"
$ADB push root_part /data/user/0/com.android.virtualization.terminal/files/linux/root_part

# 2. Push staged workstation binaries & configs (synced to /mnt/deb_root on boot)
$ADB shell "mkdir -p /data/adb/sheng_boot/bin"
$ADB push ./sheng_boot_bin/. /data/adb/sheng_boot/bin/
$ADB shell "chmod 0755 /data/adb/sheng_boot/bin/sheng-kbd-keepalive /data/adb/sheng_boot/bin/kwin_wayland_sheng /data/adb/sheng_boot/bin/sheng-input-mux /data/adb/sheng_boot/bin/sheng-pw-bridge /data/adb/sheng_boot/bin/sheng-bwrap"

# 3. Also copy Turnip KGSL Vulkan ICD (libvulkan_freedreno.so) built from patched external/mesa3d
#    into /data/adb/sheng_boot/libvulkan_freedreno.so (or build Mesa Turnip in Debian with kgsl enabled).

# 4. Reboot and launch the Terminal app to start KDE Plasma 6 on demand
$ADB reboot
```
