# Magisk 31.1, Integrity Stack & Attestation Guide (`sheng`)

This document describes the verified root, Magisk, and Play Integrity architecture deployed on `<DEVICE_SERIAL>` (persisted in `source/device/xiaomi/sheng`, branch `sheng`).

## 1. Magisk 31.1 (`31100`) User-App & Daemon Architecture

### Why Magisk MUST Be a User App

- `lineage_sheng.mk` intentionally **excludes** `Magisk` from `PRODUCT_PACKAGES` (never ship `/product/app/Magisk/Magisk.apk`). Magisk 31.1 rejects installation with `FLAG_SYSTEM`.
- Instead, `device.mk` copies `preseed/staged/Magisk.apk` into `/system/etc/magisk_preseed/Magisk.apk.preseed`.
- On boot (`init.sheng.preseed.rc` -> `/system/bin/preseed_magisk_modules.sh`), `ensure_magisk_env()` copies it to `/data/adb/magisk.apk`, and `/data/adb/service.d/00-install-magisk-apk.sh` installs `com.topjohnwu.magisk` as a normal user app via `cat /data/adb/magisk.apk | pm install -r -g -S "$APK_SIZE"` after `sys.boot_completed=1`.

### Complete `/data/adb/magisk` + `/debug_ramdisk` (`0711`) + Symlink Design

To satisfy Magisk Manager `env_check 31.1 31100 == 0` and native `magisk --install-module`:

1. **`ensure_magisk_env()`** extracts all 15 official companion scripts and arm64 binaries (`addon.d.sh`, `app_functions.sh`, `boot_patch.sh`, `main.jar`, `module_installer.sh`, `uninstaller.sh`, `util_functions.sh`, `bootctl`, `busybox`, `init-ld`, `magisk`, `magiskboot`, `magiskinit`, `magiskpolicy`, plus `magisk32`) into `/data/adb/magisk/`, symlinks `/data/adb/magisk/su -> magisk`, and labels everything `u:object_r:magisk_file:s0`.
2. **Module lifecycle promotion**: Before loading `sepolicy.rule` or `post-fs-data.sh`, `start_magiskd()` processes pending `/data/adb/modules/*/remove` markers (running `uninstall.sh` with a 10s timeout) and promotes `/data/adb/modules_update/<mod>` into `/data/adb/modules/<mod>`.
3. **`/debug_ramdisk` & `/product/bin` `tmpfs magisk` mounts (`0711` socket traversal)**:
   - `start_magiskd()` resolves the daemon binary in strict order: `/data/adb/magisk/magisk` -> `/system/bin/magisk.real` -> non-symlink `/system/bin/magisk` (all 11 world-readable `/system/{bin,xbin}/{su,magisk*}` files are removed from `/system` so apps cannot `stat()` them directly).
   - Mounts `/debug_ramdisk` with source **`magisk`** (`mount -t tmpfs -o mode=755 magisk /debug_ramdisk`), starts `magisk --daemon`, creates `/debug_ramdisk/{su,resetprop} -> magisk`, and mirrors `/product/bin` onto `tmpfs magisk` with `/product/bin/magisk` + `/product/bin/{su,resetprop} -> ./magisk` (`which su` == `/product/bin/su`).
   - Creates `/debug_ramdisk/.magisk/{device,preinit,busybox}`, populates `/debug_ramdisk/.magisk/device/preinit` with the `metadata` block device major:minor node, bind-mounts `/metadata/magisk` -> `/debug_ramdisk/.magisk/preinit`, and installs busybox applets.
   - Applies **`chmod 0711`** and `u:object_r:magisk_file:s0` to `/debug_ramdisk`, `/debug_ramdisk/.magisk`, and `/debug_ramdisk/.magisk/device` so Magisk Manager (exempted in `zygisk-assistant/policy.conf`) can traverse to `.magisk/device/socket`, while `zygisk-assistant` cleanly unmounts `/debug_ramdisk` and `/product/bin` from all non-exempt apps (`com.android.vending`, `com.google.android.gms`, etc.).
4. **SELinux Enforcing**: `magiskpolicy --live --magisk` loads base Magisk/Vector/Linux-desktop rules plus module `sepolicy.rule` entries, `deny { untrusted_app isolated_app ephemeral_app } lineage_*_service service_manager { find }`, and `allow system_server apk_data_file file { execute }` (for HMA's `libhmahook.so`) while keeping `getenforce == Enforcing`.

## 2. Verified 3/3 GREEN Integrity Module Stack

Live Play Store Check Integrity verdict on `<DEVICE_SERIAL>` (persists across cold reboot):
**`[MEETS_BASIC_INTEGRITY, MEETS_DEVICE_INTEGRITY, MEETS_STRONG_INTEGRITY]`** (pre-reboot `TestId: dGVzdGluZy02d2thbjN3azE3YWtxZzBxeHN3YWc3`, post-cold-reboot `TestId: dGVzdGluZy03dzZrZHpxbGpzcGEwaHprem42Y2xq`); X (`com.twitter.android`) Google Sign-In account picker (`GoogleSignInActivity`) unblocked cleanly.

| Module | Version | Key Configuration |
| --- | --- | --- |
| **Zygisk Next** (`zygisksu`) | `1.5.2 (864)` | Magisk built-in zygisk disabled (`settings.zygisk=0`), `settings.denylist=1`, `denylist_enforce=0`, `memory_type=0`, `linker=1`; `com.google.android.gms` & `com.android.vending` removed from denylist (`com.twitter.android` & banking apps kept). |
| **Zygisk Assistant** (`zygisk-assistant`) | `v2.1.4-fuxi.1` (core only) | Installs `module.prop`, `zygisk/*.so`, and `policy.conf` (`exempt com.topjohnwu.magisk`) ONLY (no `post-fs-data.sh`/`service.sh`, preserving late `ro.debuggable=0` + `adb root`). Unmounts `/debug_ramdisk`, `/product/bin`, `/product/etc/permissions`, and `/product/priv-app/GmsCore` (`tmpfs magisk`) from `vending`/`gms`. |
| **栖序认证修复** (`qixu_integrity_repair`) | `1.1.0-sheng` | Installed natively via `magisk --install-module` (`compatible()` patched to accept `sheng` on SDK 36). Stages `privapp-permissions-fuxi-gms.xml` (`GET_ROLE_HOLDERS: granted=true`) + signed `GmsCore` splits mounted via `tmpfs magisk` in `/data/adb/post-fs-data.d/08-sheng-prop-spoof.sh`; validates PIF v19 + TrickyStore keybox/patch. |
| **PlayIntegrityFork** (`playintegrityfix`) | `v19` (`190000`) | `bluejay_beta` (`ZP11.261016.008`, `2026-11-05`), `ro.board.first_api_level=32`, `ro.product.first_api_level=32`, `spoofBuild=1`, `spoofProps=1`, **`spoofVendingFinger=1`**, **`spoofSignature=1`**, `spoofProvider=0`, `spoofVendingSdk=0`, `skipdelprop` + `skippersistprop`. |
| **TrickyStore** (`tricky_store`) | `v1.4.1 (245)` | `target.txt`: `!` on `com.google.android.gms!`, `gr.nikolasspyr.integritycheck!`, `io.github.vvb2060.keyattestation!`; bare (leaf-hack) on `com.android.vending`, `com.google.android.gsf`, `android`, `com.twitter.android` (enforced by `/data/adb/post-fs-data.d/07-tricky-keybox-guard.sh`). `security_patch.txt`: `system=202611`, `boot=2026-09-05`, `vendor=2026-09-05`. Active unrevoked `TAKR/47` keybox (`0600`). |
| **Sheng Sig Spoof** (`sheng_sig_spoof`) | `1.0.0` | Standalone arm64 Zygisk v5 module targeting `com.android.vending*` & `com.google.android.gms*` (skipping `gms.unstable`), swapping `PackageInfo.CREATOR` signature for `"android"` with public `releasekey.x509.pem` DER bytes (paired with `/system/etc/security/otacerts.zip` containing only `releasekey.x509.pem`). |
| **Vector + Hide My Applist** (`zygisk_vector` + `com.tsng.hidemyapplist`) | `v2.2 (3080)` + `v3.8.3.r520` | HMA enabled in Vector scoped to `system/0`; `/data/misc/systemkeys/hide_my_applist_shengpadcleanhma/config.json` (`0600`, `system:system`, `systemkeys_data_file`) hides `com.topjohnwu.magisk`, `com.tsng.hidemyapplist`, `com.android.rkpdapp`, `com.android.virtualization.terminal`, and all 25 `org.lineageos.*`/`lineageos.platform` packages from `vending` (`aggressiveFilter: true`), `gms`, and `gsf`. |
| **Specter** (`specter`) | `2.0.0` | **DISABLED** (`/data/adb/modules/specter/disable`, auto-overwrite toggles zeroed) so nothing conflicts with `qixu_integrity_repair`, `target.txt`, `keybox.xml`, or `custom.pif.prop`. |

## 3. Consistent Stock Props, Checkin Fix & Late `ro.debuggable=0`

1. **Consistent Stock Props & Android 16 Release Alignment** (`start_magiskd()`, `08-sheng-prop-spoof.sh`, `99-sheng-boot.sh`):
   - All partitions aligned consistently to stock `sheng` (`Xiaomi/sheng/sheng:15/AQ3A.240810.002/OS2.0.211.0.VNXCNXM:user/release-keys`, `build.id=AQ3A.240810.002`, `version.incremental=OS2.0.211.0.VNXCNXM`, `display.id=OS2.0.211.0.VNXCNXM`, `model=24018RPACC`, `model_for_attestation=24018RPACC`, `flavor=sheng-user`, `host=builder`, `user=builder`).
   - All 8 partitions (`""`, `system`, `product`, `system_ext`, `vendor`, `odm`, `vendor_dlkm`, `system_dlkm`) report `build.version.release=16` (eliminating A13 vendor prop leaks); `ro.lineage.*` deleted; `ro.boot.vbmeta.device_state=locked`, `ro.boot.veritymode=enforcing`, `ro.boot.verifiedbootstate=green`, `ro.boot.flash.locked=1`, `ro.boot.vbmeta.digest` left empty (matching `fuxi`; `/data/adb/boot_hash` kept for TrickyStore).
   - Because stock `sheng` fingerprint is Android 15 CN (`:15/...VNXCNXM`) while OS/attestation is Android 16 (`160000`), **`spoofVendingFinger=1`** in PIF v19 (`google/bluejay_beta/bluejay:CANARY/ZP11.261016.008/16754936:user/release-keys`) is required for Play Store to award `DEVICE` + `STRONG`.
2. **GMS Checkin SELinux Context**:
   - `/data/misc_ce/0/checkin` is set to `system:cache`, `0770`, **`u:object_r:checkin_data_file:s0:c512,c768`** (persisted in `08-sheng-prop-spoof.sh`), fixing GMS `CheckinUtil` `EACCES` on `checkin_id_token`.
3. **Late `ro.debuggable=0` & `service.adb.root` Cleanup Preserving `adb root`**:
   - `start_magiskd()` strips `resetprop_if_diff ro.debuggable 0` from PIF's `post-fs-data.sh` so `ro.debuggable=1` stays active during early boot.
   - `99-sheng-boot.sh` sets `service.adb.root=1`, restarts `adbd` if needed, polls `/proc/$(pidof adbd)/status` until `Uid: 0 0 0 0` is verified, and **only then** executes `resetprop -n ro.debuggable 0` and `resetprop -n --delete service.adb.root`.
   - Cold-boot `bin/adb-pad shell id` stays `uid=0(root)` while apps observe `ro.debuggable=0` and empty `service.adb.root`.

## 4. Anti-Risk-Control Single-Shot Verification Protocol

**Never spam Play Store Check Integrity or X login.** Follow this two-gate protocol:

### Gate 1: Local / Offline Checks (Zero Network Calls — Must Be 100% Green First)

```sh
ADB=${WORKSPACE_ROOT}/bin/adb-pad
$ADB shell "getenforce; id; getprop ro.debuggable; getprop ro.product.model; getprop ro.product.model_for_attestation; getprop ro.build.display.id; getprop ro.build.version.security_patch; getprop ro.vendor.build.security_patch; getprop ro.boot.vbmeta.device_state; getprop ro.boot.veritymode"
$ADB shell "/debug_ramdisk/magisk --path; /data/adb/magisk/magisk -v; /data/adb/magisk/magisk -V"
```

- Confirm `getenforce=Enforcing`, `id=uid=0(root)`, `ro.debuggable=0`, `model=24018RPACG`, patches `2026-11-05`, zero Magisk/Specter/TrickyStore/PIF/Zygisk SELinux AVC denials.
- If inspecting `/data/misc/keystore/persistent.sqlite` offline (to verify cert issuer, `deviceLocked=TRUE`, `verifiedBootState=0`, `verifiedBootHash == ro.boot.vbmeta.digest`, `osPatchLevel=202611`, `[717]=24018RPACG`), delete any temporary scratch copy immediately after inspection.
- Verify zero `keybox.xml` or private key material exists in `${WORKSPACE_ROOT}/source` or `${WORKSPACE_ROOT}/`.

### Gate 2: Single Live Check (Only After Gate 1 Passes)

1. Confirm device internet/proxy reachability to Google (`204` check) before triggering any integrity call.
2. Clear stale Play Store / PIF process state once (`am force-stop com.android.vending` and `/data/adb/modules/playintegrityfix/killpi.sh`).
3. Run **at most 1** `Play Store -> Developer Options -> Check Integrity` check and record `Labels`, `Build fingerprint`, `Brand`, `Device`, `Model`.
4. Only if Play Integrity improves (or on a deliberate single test), run **at most 1** X (`com.twitter.android`) Google Sign-In check.

## 5. Rotating Keybox / Refreshing PIF With `qixu_integrity_repair`

`qixu_integrity_repair` (`1.1.0-sheng`) manages automated PIF Canary + unrevoked TAKR keybox refresh (`sh /data/adb/modules/qixu_integrity_repair/bin/qixu-integrity doctor` or `repair`).

1. Keep any private `keybox.xml` **outside** `source/`, `${WORKSPACE_ROOT}/`, and git (never commit or copy into any repo).
2. If `qixu-integrity repair` refreshes `custom.pif.prop`, ensure **`spoofVendingFinger=1`** and **`spoofSignature=1`** remain enabled in `/data/adb/modules/playintegrityfix/custom.pif.prop` (required on `sheng` until a private-release-key-signed Android 16 ROM build replaces the `:15/...VNXCNXM` fingerprint & AOSP `platform` testkey).
3. If replacing `keybox.xml` manually:
   ```sh
   ADB=${WORKSPACE_ROOT}/bin/adb-pad
   $ADB push /path/to/private/keybox.xml /data/adb/tricky_store/keybox.xml
   $ADB shell "chown 0:0 /data/adb/tricky_store/keybox.xml && chmod 0600 /data/adb/tricky_store/keybox.xml && rm -f /data/adb/tricky_store/key_db/keystore.db* && sync"
   $ADB reboot
   ```
4. Wait for cold boot settle (~15s after `sys.boot_completed=1`), verify Gate 1 locally (including zero `debug_ramdisk`/`magisk` in `vending`/`gms` `mountinfo` and HMA `Hooks installed`), then execute **1** Gate 2 Play Store Check Integrity check.
