# Build, Incremental Sync & Safe Flashing Guide (`sheng`)

All device ADB commands use [`${WORKSPACE_ROOT}/bin/adb-pad`](../bin/adb-pad) (`ANDROID_ADB_SERVER_PORT=5037`, serial `<DEVICE_SERIAL>`). Fastboot commands use `fastboot -s <DEVICE_SERIAL>`.

## 1. Pre-Build Branch & Environment Setup

`sheng` shares the AOSP/LineageOS 23.2 source tree at `${WORKSPACE_ROOT}/source` (`-> ${AOSP_ROOT}`) via `.repo/local_manifests/sheng.xml`.

```sh
# 1. Inspect repo branch states (must never touch dirty pudding WIP repos)
${WORKSPACE_ROOT}/bin/repo-profile status

# 2. For full sheng builds, switch the 6 clean mixed repos to branch sheng
${WORKSPACE_ROOT}/bin/repo-profile switch sheng

# 3. Verify Pad repos are visible to repo
cd ${WORKSPACE_ROOT}/source && repo list | grep -E 'sheng|sm8550|MIUISuperMarket|TouchService'
```

Always isolate build output with `OUT_DIR=out/sheng`:

```bash
cd ${WORKSPACE_ROOT}/source
source build/envsetup.sh
export OUT_DIR=out/sheng
lunch lineage_sheng-bp4a-userdebug
```

## 2. Module & Full ROM Compilation

### Incremental Module Builds (Preferred Daily Loop)

```bash
# Refresh rate Settings RRO overlays
m SettingsOverlayCommon SettingsOverlaySheng

# Preseed / init scripts
m preseed_magisk_modules.sh apply_privacy_policy.sh init.device.rc

# TerminalApp (Wayland HWC Linux host)
m VmTerminalApp
```

### Full Image Build

```bash
# Ensure >= 80 GiB free on host ext4 and Windows E: before full builds
df -h /home/dev
m bacon
```

Artifacts land under `${WORKSPACE_ROOT}/source/out/sheng/target/product/sheng/`.

## 3. Incremental Deployment on `<DEVICE_SERIAL>`

Because `<DEVICE_SERIAL>` keeps `adb root` (`uid=0`) even with late `ro.debuggable=0`, incremental updates to scripts, overlays, and desktop binaries do not require full flashing:

```sh
ADB=${WORKSPACE_ROOT}/bin/adb-pad

# Confirm root shell & target device
$ADB get-state
$ADB shell id
$ADB remount

# Example 1: Deploy preseed_magisk_modules.sh
$ADB push ${WORKSPACE_ROOT}/source/device/xiaomi/sheng/init/preseed_magisk_modules.sh /system/bin/preseed_magisk_modules.sh
$ADB shell "chown 0:0 /system/bin/preseed_magisk_modules.sh && chmod 0755 /system/bin/preseed_magisk_modules.sh && chcon u:object_r:system_file:s0 /system/bin/preseed_magisk_modules.sh"

# Example 2: Deploy Settings RRO overlays to /vendor/overlay/
OUT_PROD=${WORKSPACE_ROOT}/source/out/sheng/target/product/sheng
$ADB push "$OUT_PROD/vendor/overlay/SettingsOverlayCommon.apk" /vendor/overlay/SettingsOverlayCommon.apk
$ADB push "$OUT_PROD/vendor/overlay/SettingsOverlaySheng.apk" /vendor/overlay/SettingsOverlaySheng.apk
$ADB shell "chown 0:0 /vendor/overlay/SettingsOverlayCommon.apk /vendor/overlay/SettingsOverlaySheng.apk && chmod 0644 /vendor/overlay/SettingsOverlayCommon.apk /vendor/overlay/SettingsOverlaySheng.apk && chcon u:object_r:vendor_overlay_file:s0 /vendor/overlay/SettingsOverlayCommon.apk /vendor/overlay/SettingsOverlaySheng.apk"

# Single cold reboot to apply post-fs-data + idmap2 + 99-sheng-boot.sh
$ADB reboot
```

If `adbd` ever drops out of `uid=0` while `ro.debuggable=0` is active, recover root ADB over USB via Magisk `su`:

```sh
$ADB shell "su -c 'resetprop -n ro.debuggable 1; setprop service.adb.root 1; setprop ctl.restart adbd'"
```

## 4. Host-Side Magisk 31.1 `init_boot.img` Patching

Patch `init_boot.img` on the host before flashing using `source/device/xiaomi/sheng/scripts/patch_init_boot_magisk.sh`:

```bash
${WORKSPACE_ROOT}/source/device/xiaomi/sheng/scripts/patch_init_boot_magisk.sh \
    ${WORKSPACE_ROOT}/source/out/sheng/target/product/sheng/init_boot.img \
    ${WORKSPACE_ROOT}/out/init_boot_magisk_sheng.img
```

- Uses `libmagiskboot.so` (x86_64) + `boot_patch.sh` extracted from `device/xiaomi/sheng/preseed/staged/Magisk.apk` (default `MAGISK_APK`).
- Sets `BOOTMODE=true`, `KEEPVERITY=true`, `KEEPFORCEENCRYPT=true`, and `PREINITDEVICE=metadata` for Android 16 GKI Boot v4.

## 5. Safe Partition Backup & Flashing Rules (`SM8550` / `sheng`)

### Stock Firmware Baseline

- Active vendor/firmware baseline: **HyperOS 2.0 `OS2.0.211.0.VNXCNXM`** (`NX` = `sheng`; never flash `NA` Xiaomi 14 Ultra phone firmware).
- Minimum host platform-tools: `>= 34.0.5` (`Android SDK platform-tools `{adb,fastboot}``).

### Direct-Stream Critical Partition Backup

Always stream critical partitions directly to the host (never stage in recovery `/tmp` tmpfs):

```sh
ADB=${WORKSPACE_ROOT}/bin/adb-pad
mkdir -p ${BACKUP_ROOT}/partitions
for part in persist boot_a boot_b init_boot_a init_boot_b vendor_boot_a vendor_boot_b dtbo_a dtbo_b vbmeta_a vbmeta_b modemst1 modemst2 fsg fsc; do
    $ADB exec-out "dd if=/dev/block/by-name/$part 2>/dev/null" > "${BACKUP_ROOT}/partitions/${part}.img"
done
```

### SM8550 Fastboot & Recovery Rules

```sh
FB="fastboot -s <DEVICE_SERIAL>"

# 1. Verify unlock & active slot
$FB getvar unlocked        # must be: unlocked: yes
$FB getvar current-slot    # a or b

# 2. Recovery MUST be flashed to dedicated slots (SM8550 ABL rejects 'fastboot boot')
$FB flash recovery_a recovery.img
$FB flash recovery_b recovery.img
$FB reboot recovery

# 3. Bootloop recovery (clear stale BCB in misc)
$FB erase misc && $FB set_active a && $FB reboot
```

- **Pathway A — Recovery Sideload (preferred for full ROM zips)**: Boot recovery -> Format Data (mandatory when switching between HyperOS and LineageOS due to FBE v2 KeyMint key separation) -> ADB Sideload via `${WORKSPACE_ROOT}/bin/adb-pad sideload <rom>.zip`.
- **Pathway B — Userspace `fastbootd` (individual dynamic partitions inside `super`)**:
  ```sh
  $FB reboot fastboot
  $FB getvar is-userspace                                       # must return: yes
  $FB snapshot-update cancel
  $FB flash --disable-verity --disable-verification vbmeta vbmeta.img
  # If resizing super from stock HyperOS, remove unused mi_ext_a/b first:
  # $FB delete-logical-partition mi_ext_a && $FB delete-logical-partition mi_ext_b
  $FB flash system system.img
  $FB flash system_ext system_ext.img
  $FB flash product product.img
  ```
  Note: Full `super.img` is flashed in bootloader fastboot; logical partitions (`system`, `vendor`, `product`, `system_ext`, `odm`) can ONLY be flashed in userspace `fastbootd`.

### Hard Flashing Safety Bans

1. **NEVER wipe or format `/persist`**: Destroys factory Wi-Fi/BT MACs, sensor calibration, and Widevine L1 permanently.
2. **NEVER run `flash_all_lock.*` or `fastboot oem lock`**: Re-locking the bootloader on China hardware (`24018RPACC`) with non-CN/custom images causes an unrecoverable cross-region brick.
3. **NEVER downgrade below `CURRENT_ANTI_VER`**: On SM8550, `fastboot getvar anti` returns `Unknown variable`, but XBL/ABL still enforces QFPROM anti-rollback — always inspect `grep CURRENT_ANTI_VER flash_all.sh` first. EDL 9008 recovery on SM8550 requires Xiaomi server RSA authentication (Mi Auth).
4. **NEVER roll back from LineageOS to HyperOS with `flash_all_except_data_storage.sh`**: Incompatible FBE v2 keys cause an immediate decryption RescueParty bootloop; use `flash_all.sh` (which wipes userdata and preserves unlocked BL).
