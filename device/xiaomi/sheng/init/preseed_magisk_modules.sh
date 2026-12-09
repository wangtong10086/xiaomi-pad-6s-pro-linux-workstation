#!/system/bin/sh
# ==============================================================================
# Synchronous Magisk Modules & Seed Environment Seeding Script
# Authoritative Source: ORIGINAL_REQUEST.md §R2, PROJECT.md FEAT-07
# Executed during init "on post-fs-data" before Zygote starts.
# Populates /data/adb/modules/zygisk_vector, zygisksu, configs, and magisk.db.
# ==============================================================================

set -u

PRESEED_MARKER="/data/adb/.preseed_complete"
SOURCE_DIR="/system/etc/magisk_preseed"

# Ensure /data/adb/magisk contains complete official Magisk companion scripts & binaries
ensure_magisk_env() {
    APK="/data/adb/magisk.apk"
    if [ ! -f "$APK" ]; then
        if [ -f /product/app/Magisk/Magisk.apk ]; then
            cp -af /product/app/Magisk/Magisk.apk "$APK" 2>/dev/null || true
        elif [ -f "${SOURCE_DIR}/Magisk.apk.preseed" ]; then
            cp -af "${SOURCE_DIR}/Magisk.apk.preseed" "$APK" 2>/dev/null || true
        elif [ -f "${SOURCE_DIR}/Magisk.apk" ]; then
            cp -af "${SOURCE_DIR}/Magisk.apk" "$APK" 2>/dev/null || true
        fi
        if [ -f "$APK" ]; then
            chown 0:0 "$APK" 2>/dev/null || true
            chmod 0644 "$APK" 2>/dev/null || true
        fi
    fi

    NEED_EXTRACT=0
    for f in addon.d.sh app_functions.sh boot_patch.sh main.jar module_installer.sh uninstaller.sh util_functions.sh \
             bootctl busybox init-ld magisk magiskboot magiskinit magiskpolicy; do
        if [ ! -f "/data/adb/magisk/$f" ]; then
            NEED_EXTRACT=1
            break
        fi
    done

    if [ "$NEED_EXTRACT" -eq 1 ] && [ -f "$APK" ] && [ -x /system/bin/unzip ]; then
        TMP_DIR="/data/adb/.magisk_extract_$$"
        rm -rf "$TMP_DIR"
        mkdir -p "$TMP_DIR" /data/adb/magisk
        EXTRACT_OK=1
        for f in addon.d.sh app_functions.sh boot_patch.sh main.jar module_installer.sh uninstaller.sh util_functions.sh; do
            /system/bin/unzip -p "$APK" "assets/$f" > "$TMP_DIR/$f" 2>/dev/null || EXTRACT_OK=0
        done
        for pair in libbootctl.so:bootctl libbusybox.so:busybox libinit-ld.so:init-ld libmagisk.so:magisk libmagiskboot.so:magiskboot libmagiskinit.so:magiskinit libmagiskpolicy.so:magiskpolicy; do
            src="${pair%%:*}"
            dst="${pair#*:}"
            /system/bin/unzip -p "$APK" "lib/arm64-v8a/$src" > "$TMP_DIR/$dst" 2>/dev/null || EXTRACT_OK=0
        done
        /system/bin/unzip -p "$APK" "lib/armeabi-v7a/libmagisk.so" > "$TMP_DIR/magisk32" 2>/dev/null || true
        if [ "$EXTRACT_OK" -eq 1 ] && [ -s "$TMP_DIR/busybox" ] && [ -s "$TMP_DIR/util_functions.sh" ]; then
            cp -af "$TMP_DIR"/* /data/adb/magisk/ 2>/dev/null || true
            ln -sf magisk /data/adb/magisk/su 2>/dev/null || true
            chown -R 0:0 /data/adb/magisk 2>/dev/null || true
            chmod 0755 /data/adb/magisk /data/adb/magisk/* 2>/dev/null || true
            chmod 0644 /data/adb/magisk/main.jar 2>/dev/null || true
            chcon -R u:object_r:magisk_file:s0 /data/adb/magisk 2>/dev/null || true
            chcon -h u:object_r:magisk_file:s0 /data/adb/magisk/su 2>/dev/null || true
        fi
        rm -rf "$TMP_DIR"
    fi
}

# Start Magisk daemon natively on boot
start_magiskd() {
    echo $$ > /sys/fs/cgroup/cgroup.procs 2>/dev/null || true

    ensure_magisk_env

    # Process pending Magisk module removals and modules_update promotions before sepolicy/post-fs-data
    for d in /data/adb/modules/*; do
        [ -d "$d" ] || continue
        if [ -f "$d/remove" ]; then
            if [ -f "$d/uninstall.sh" ]; then
                if command -v timeout >/dev/null 2>&1; then
                    timeout 10 /system/bin/sh "$d/uninstall.sh" </dev/null >/dev/null 2>&1 || true
                else
                    /system/bin/sh "$d/uninstall.sh" </dev/null >/dev/null 2>&1 || true
                fi
            fi
            rm -rf "$d"
        fi
    done
    if [ -d /data/adb/modules_update ]; then
        for u in /data/adb/modules_update/*; do
            [ -d "$u" ] || continue
            mod="$(basename "$u")"
            [ -n "$mod" ] || continue
            rm -rf "/data/adb/modules/$mod"
            mv -f "$u" "/data/adb/modules/$mod"
            rm -f "/data/adb/modules/$mod/update" "/data/adb/modules/$mod/remove"
        done
        rmdir /data/adb/modules_update 2>/dev/null || true
    fi

    # Preserve ro.debuggable=1 globally so adb root stays functional even after upstream PIF upgrades
    # (ro.debuggable=0 is spoofed per-process inside gms.unstable via custom.pif.prop)
    if [ -f /data/adb/modules/playintegrityfix/post-fs-data.sh ] && \
       grep -q '^[[:space:]]*resetprop_if_diff ro\.debuggable 0' /data/adb/modules/playintegrityfix/post-fs-data.sh 2>/dev/null; then
        sed -i 's/^[[:space:]]*resetprop_if_diff ro\.debuggable 0/# Preserved on sheng userdebug for adb root: resetprop_if_diff ro.debuggable 0/' \
            /data/adb/modules/playintegrityfix/post-fs-data.sh 2>/dev/null || true
    fi

    MPOL="/data/adb/magisk/magiskpolicy"
    [ -x "$MPOL" ] || MPOL="/system/bin/magiskpolicy"
    if [ -x "$MPOL" ]; then
        "$MPOL" --live --magisk \
            "allow artd xposed_file { file dir } *" \
            "allow art_exec xposed_file { file dir } *" \
            "type_transition artd xposed_file process dex2oat" \
            "allow dex2oat su unix_stream_socket { connectto read write getattr getopt }" \
            "allow artd su unix_stream_socket { connectto read write getattr getopt }" \
            "allow system_server nano_device chr_file { ioctl read write getattr open }" \
            "allow vmlauncher_app adb_data_file file { read getattr open map execute }" \
            "allow vmlauncher_app system_file file { read getattr open map execute }" \
            2>/dev/null || true
        for d in /data/adb/modules/*; do
            [ -d "$d" ] && [ ! -f "$d/disable" ] && [ ! -f "$d/remove" ] || continue
            if [ -f "$d/sepolicy.rule" ]; then
                "$MPOL" --live --apply "$d/sepolicy.rule" 2>/dev/null || true
            fi
        done
        "$MPOL" --live \
            "allow vmlauncher_app { su magisk } unix_stream_socket { connectto read write getattr getopt setopt shutdown }" \
            "allow vmlauncher_app { su magisk } fd use" \
            "allow { su magisk } vmlauncher_app fd use" \
            "allow vmlauncher_app privapp_data_file dir { open read getattr search }" \
            "allow vmlauncher_app privapp_data_file sock_file { open read write getattr setattr }" \
            "allow mi_thermald vendor_sysfs_displayfeature dir search" \
            2>/dev/null || true
    fi

    MAGISK_BIN=""
    if [ -x /data/adb/magisk/magisk ]; then
        MAGISK_BIN="/data/adb/magisk/magisk"
    elif [ -x /system/bin/magisk.real ]; then
        MAGISK_BIN="/system/bin/magisk.real"
    elif [ ! -L /system/bin/magisk ] && [ -x /system/bin/magisk ]; then
        MAGISK_BIN="/system/bin/magisk"
    fi

    if ! pidof magiskd >/dev/null 2>&1; then
        mount -t tmpfs -o mode=755 magisk /debug_ramdisk 2>/dev/null || true
        mkdir -p /debug_ramdisk/.magisk/device
        if [ -n "${MAGISK_BIN}" ]; then
            cp -af "${MAGISK_BIN}" /debug_ramdisk/magisk
            chmod 0755 /debug_ramdisk/magisk
            (cd /debug_ramdisk && ./magisk --daemon)
        fi
    fi

    if [ -x /debug_ramdisk/magisk ]; then
        ln -sf magisk /debug_ramdisk/resetprop 2>/dev/null || true
        ln -sf magisk /debug_ramdisk/su 2>/dev/null || true
    elif [ -n "${MAGISK_BIN}" ]; then
        mkdir -p /debug_ramdisk/.magisk/device 2>/dev/null || true
        cp -af "${MAGISK_BIN}" /debug_ramdisk/magisk 2>/dev/null || true
        chmod 0755 /debug_ramdisk/magisk 2>/dev/null || true
        ln -sf magisk /debug_ramdisk/resetprop 2>/dev/null || true
        ln -sf magisk /debug_ramdisk/su 2>/dev/null || true
    fi

    # Complete $MAGISKTMP/.magisk/{device/preinit,preinit,busybox} for Magisk Manager env_check & module install
    mkdir -p /debug_ramdisk/.magisk/device /debug_ramdisk/.magisk/preinit /debug_ramdisk/.magisk/busybox /metadata/magisk 2>/dev/null || true
    # Allow non-root apps (e.g. Magisk Manager & su callers) to traverse to .magisk/device/socket (0711, no listing)
    chmod 0711 /debug_ramdisk /debug_ramdisk/.magisk /debug_ramdisk/.magisk/device 2>/dev/null || true
    chcon u:object_r:magisk_file:s0 /debug_ramdisk/.magisk /debug_ramdisk/.magisk/device 2>/dev/null || true
    if [ ! -b /debug_ramdisk/.magisk/device/preinit ] && [ -e /dev/block/by-name/metadata ]; then
        PREINIT_MAJ=$((0x$(stat -L -c "%t" /dev/block/by-name/metadata 2>/dev/null || echo 0)))
        PREINIT_MIN=$((0x$(stat -L -c "%T" /dev/block/by-name/metadata 2>/dev/null || echo 0)))
        if [ "${PREINIT_MAJ:-0}" -gt 0 ]; then
            rm -f /debug_ramdisk/.magisk/device/preinit 2>/dev/null || true
            mknod /debug_ramdisk/.magisk/device/preinit b "$PREINIT_MAJ" "$PREINIT_MIN" 2>/dev/null || true
            chmod 0600 /debug_ramdisk/.magisk/device/preinit 2>/dev/null || true
        fi
    fi
    if ! grep -q " /debug_ramdisk/.magisk/preinit " /proc/mounts 2>/dev/null; then
        mount -o bind /metadata/magisk /debug_ramdisk/.magisk/preinit 2>/dev/null || true
    fi
    if [ -x /data/adb/magisk/busybox ] && [ ! -x /debug_ramdisk/.magisk/busybox/busybox ]; then
        cp -af /data/adb/magisk/busybox /debug_ramdisk/.magisk/busybox/busybox 2>/dev/null || true
        chmod 0755 /debug_ramdisk/.magisk/busybox/busybox 2>/dev/null || true
        chcon u:object_r:magisk_file:s0 /debug_ramdisk/.magisk/busybox/busybox 2>/dev/null || true
        /debug_ramdisk/.magisk/busybox/busybox --install -s /debug_ramdisk/.magisk/busybox 2>/dev/null || true
    fi

    # Mirror /product/bin onto tmpfs (source=magisk) with magisk/su/resetprop so non-root apps unmount it cleanly
    if [ -x /debug_ramdisk/magisk ] && ! grep -q " /product/bin tmpfs " /proc/mounts 2>/dev/null; then
        _PBIN_STAGE="/debug_ramdisk/.pbin_stage"
        rm -rf "$_PBIN_STAGE"
        mkdir -p "$_PBIN_STAGE"
        cp -a /product/bin/. "$_PBIN_STAGE/" 2>/dev/null || true
        if mount -t tmpfs -o mode=755 magisk /product/bin 2>/dev/null; then
            cp -a "$_PBIN_STAGE/." /product/bin/ 2>/dev/null || true
            touch /product/bin/magisk 2>/dev/null || true
            mount -o bind /debug_ramdisk/magisk /product/bin/magisk 2>/dev/null || cp -af /debug_ramdisk/magisk /product/bin/magisk 2>/dev/null || true
            ln -sf ./magisk /product/bin/su 2>/dev/null || true
            ln -sf ./magisk /product/bin/resetprop 2>/dev/null || true
            chown 0:2000 /product/bin 2>/dev/null || true
            chmod 0755 /product/bin /product/bin/magisk 2>/dev/null || true
            chcon u:object_r:system_file:s0 /product/bin 2>/dev/null || true
            chcon u:object_r:magisk_file:s0 /product/bin/magisk 2>/dev/null || true
            chcon -h u:object_r:magisk_file:s0 /product/bin/su /product/bin/resetprop 2>/dev/null || true
            mount -o remount,ro /product/bin 2>/dev/null || true
        fi
        rm -rf "$_PBIN_STAGE"
        unset _PBIN_STAGE
    fi

    export PATH="/debug_ramdisk:/product/bin:/data/adb/magisk:${PATH}"
    export ZYGISK_ENABLED=0

    # Early global prop hardening before zygote64/keystore2 start (keep ro.debuggable=1 until adbd is uid=0 in 99-sheng-boot.sh)
    if [ -x /debug_ramdisk/resetprop ]; then
        /debug_ramdisk/resetprop -n ro.build.display.id OS2.0.211.0.VNXCNXM 2>/dev/null || true
        /debug_ramdisk/resetprop -n ro.build.version.security_patch 2026-11-05 2>/dev/null || true
        /debug_ramdisk/resetprop -n ro.vendor.build.security_patch 2026-11-05 2>/dev/null || true
        /debug_ramdisk/resetprop -n ro.force.debuggable 0 2>/dev/null || true
        /debug_ramdisk/resetprop -n ro.oem_unlock_supported 0 2>/dev/null || true
        /debug_ramdisk/resetprop -n ro.product.model 24018RPACC 2>/dev/null || true
        /debug_ramdisk/resetprop -n ro.product.model_for_attestation 24018RPACC 2>/dev/null || true
        /debug_ramdisk/resetprop -n ro.product.system.model 24018RPACC 2>/dev/null || true
        /debug_ramdisk/resetprop -n ro.product.product.model 24018RPACC 2>/dev/null || true
        /debug_ramdisk/resetprop -n ro.product.system_ext.model 24018RPACC 2>/dev/null || true
        /debug_ramdisk/resetprop -n ro.product.odm.model 24018RPACC 2>/dev/null || true
        /debug_ramdisk/resetprop -n ro.product.vendor.model 24018RPACC 2>/dev/null || true
        /debug_ramdisk/resetprop -n ro.boot.vbmeta.device_state locked 2>/dev/null || true
        /debug_ramdisk/resetprop -n ro.boot.veritymode enforcing 2>/dev/null || true
        /debug_ramdisk/resetprop -n ro.build.host builder 2>/dev/null || true
        /debug_ramdisk/resetprop -n ro.build.user builder 2>/dev/null || true
    fi

    if [ -z "${MAGISK_BIN}" ] && [ -x /debug_ramdisk/magisk ]; then
        MAGISK_BIN="/debug_ramdisk/magisk"
    fi
    if [ -n "${MAGISK_BIN}" ]; then
        "${MAGISK_BIN}" --sqlite "UPDATE settings SET value=0 WHERE key='zygisk';" 2>/dev/null || true
        "${MAGISK_BIN}" --sqlite "UPDATE settings SET value=1 WHERE key='denylist';" 2>/dev/null || true
    fi

    # Run post-fs-data.d hooks synchronously before surfaceflinger/zygote start
    if [ -d /data/adb/post-fs-data.d ]; then
        for s in /data/adb/post-fs-data.d/*.sh; do
            if [ -f "$s" ] && [ -x "$s" ]; then
                if command -v timeout >/dev/null 2>&1; then
                    timeout 10 /system/bin/sh "$s" </dev/null >/dev/null 2>&1 || true
                else
                    /system/bin/sh "$s" </dev/null >/dev/null 2>&1 || true
                fi
            fi
        done
    fi

    # Run enabled module post-fs-data.sh synchronously before zygote64 starts
    # (playintegrityfix early resetprops, tricky_store, zygisksu ./bin/zygiskd daemon).
    # Do NOT run module service.sh here; service-stage/TrickyStore run after boot_completed in 99-sheng-boot.sh.
    for d in /data/adb/modules/*; do
        [ -d "$d" ] && [ ! -f "$d/disable" ] && [ ! -f "$d/remove" ] || continue
        if [ -f "$d/post-fs-data.sh" ]; then
            if command -v timeout >/dev/null 2>&1; then
                timeout 10 /system/bin/sh "$d/post-fs-data.sh" </dev/null >/dev/null 2>&1 || true
            else
                /system/bin/sh "$d/post-fs-data.sh" </dev/null >/dev/null 2>&1 || true
            fi
        fi
    done

    if ! pidof vectord >/dev/null 2>&1 && [ -f /data/adb/modules/zygisk_vector/service.sh ]; then
        /system/bin/setsid /system/bin/sh -c 'echo $$ > /sys/fs/cgroup/cgroup.procs 2>/dev/null || true; export PATH="/debug_ramdisk:/data/adb/magisk:$PATH" ZYGISK_ENABLED=0; exec /system/bin/sh /data/adb/modules/zygisk_vector/service.sh' </dev/null >/dev/null 2>&1 &
    fi
    if [ -d /data/adb/service.d ]; then
        for s in /data/adb/service.d/*.sh; do
            [ "$(basename "$s")" = "99-sheng-boot.sh" ] && continue
            if [ -f "$s" ] && [ -x "$s" ]; then
                /system/bin/setsid /system/bin/sh -c 'echo $$ > /sys/fs/cgroup/cgroup.procs 2>/dev/null || true; export PATH="/debug_ramdisk:/data/adb/magisk:$PATH" ZYGISK_ENABLED=0; exec /system/bin/sh "$1"' sh "$s" </dev/null >/dev/null 2>&1 &
            fi
        done
    fi
    sleep 0.2 2>/dev/null || sleep 1
}

sync_sheng_desktop_scripts() {
    mkdir -p /data/adb/service.d /data/adb/sheng_boot

    cat <<'SHENG_BOOT_EOF' > /data/adb/service.d/99-sheng-boot.sh
#!/system/bin/sh
# Sheng boot init script
echo $$ > /sys/fs/cgroup/cgroup.procs 2>/dev/null || true
export PATH="/debug_ramdisk:/data/adb/magisk:${PATH}"
export ZYGISK_ENABLED=0

# 1. System provisioning and error dialog settings
settings put global device_provisioned 1
settings put secure user_setup_complete 1
settings put global hide_error_dialogs 1
pm disable com.google.android.setupwizard >/dev/null 2>&1 || true
pm disable org.lineageos.setupwizard >/dev/null 2>&1 || true
pm disable com.google.android.googlequicksearchbox >/dev/null 2>&1 || true
setprop wifi.interface wlan0

# 1b. Bug 3: Clear restricted networking mode / Launcher netpolicy block and ensure captive portal URLs
PREV_RNM="$(settings get global restricted_networking_mode 2>/dev/null || true)"
if [ "$PREV_RNM" != "0" ]; then
    settings put global restricted_networking_mode 0 2>/dev/null || true
fi
LAUNCHER_UID="$(cmd package list packages -U com.android.launcher3 2>/dev/null | sed -n 's/^package:com\.android\.launcher3 uid:\([0-9][0-9]*\).*/\1/p' | head -n 1)"
if [ -n "$LAUNCHER_UID" ]; then
    cmd netpolicy remove restrict-background-blacklist "$LAUNCHER_UID" 2>/dev/null || true
fi
CAP_HTTP="$(settings get global captive_portal_http_url 2>/dev/null || true)"
if [ -z "$CAP_HTTP" ] || [ "$CAP_HTTP" = "null" ]; then
    settings put global captive_portal_http_url "http://connect.rom.miui.com/generate_204" 2>/dev/null || true
fi
CAP_HTTPS="$(settings get global captive_portal_https_url 2>/dev/null || true)"
if [ -z "$CAP_HTTPS" ] || [ "$CAP_HTTPS" = "null" ]; then
    settings put global captive_portal_https_url "https://connect.rom.miui.com/generate_204" 2>/dev/null || true
fi
CAP_FB="$(settings get global captive_portal_fallback_url 2>/dev/null || true)"
if [ -z "$CAP_FB" ] || [ "$CAP_FB" = "null" ]; then
    settings put global captive_portal_fallback_url "http://connectivitycheck.platform.hicloud.com/generate_204" 2>/dev/null || true
fi
if [ "$PREV_RNM" = "1" ]; then
    SYSUI_PID="$(pidof com.android.systemui 2>/dev/null || true)"
    [ -n "$SYSUI_PID" ] && kill -TERM $SYSUI_PID 2>/dev/null || true
fi

# 1c. Bug 2B: Stop hard keyboard forcing Gboard virtual keyboard & persist CN/EN entry
settings put secure show_ime_with_hard_keyboard 0 2>/dev/null || true
GBOARD_PREFS="/data/user_de/0/com.google.android.inputmethod.latin/shared_prefs/com.google.android.inputmethod.latin_preferences.xml"
if [ -f "$GBOARD_PREFS" ]; then
    NEED_VK_CLEAN=0
    NEED_ENTRY_ADD=0
    if grep -qE "VerifyHID-Kbd|Xiaomi Keyboard" "$GBOARD_PREFS" 2>/dev/null; then
        NEED_VK_CLEAN=1
    fi
    if ! grep -q 'name="current_input_method_entry"' "$GBOARD_PREFS" 2>/dev/null; then
        NEED_ENTRY_ADD=1
    fi
    if [ "$NEED_VK_CLEAN" -eq 1 ] || [ "$NEED_ENTRY_ADD" -eq 1 ]; then
        am force-stop com.google.android.inputmethod.latin 2>/dev/null || true
        GBOARD_UID_GID="$(stat -c '%u:%g' "$GBOARD_PREFS" 2>/dev/null || true)"
        GBOARD_CTX="$(stat -c '%C' "$GBOARD_PREFS" 2>/dev/null || true)"
        if [ "$NEED_VK_CLEAN" -eq 1 ]; then
            awk '
                /<set name="show_vk_devices_names">/ { in_set=1; buf=$0 "\n"; count=0; next }
                in_set && /<\/set>/ {
                    if (count == 0) {
                        print "    <set name=\"show_vk_devices_names\" />"
                    } else {
                        printf "%s%s\n", buf, $0
                    }
                    in_set=0; buf=""; next
                }
                in_set {
                    if ($0 ~ /VerifyHID-Kbd|Xiaomi Keyboard/) next
                    if ($0 ~ /<string>/) count++
                    buf = buf $0 "\n"
                    next
                }
                { print }
            ' "$GBOARD_PREFS" > "${GBOARD_PREFS}.tmp" && mv -f "${GBOARD_PREFS}.tmp" "$GBOARD_PREFS"
        fi
        if [ "$NEED_ENTRY_ADD" -eq 1 ]; then
            awk '
                /<\/map>/ { print "    <string name=\"current_input_method_entry\">zh-CN:qwerty</string>"; print; next }
                { print }
            ' "$GBOARD_PREFS" > "${GBOARD_PREFS}.tmp" && mv -f "${GBOARD_PREFS}.tmp" "$GBOARD_PREFS"
        fi
        [ -n "$GBOARD_UID_GID" ] && chown "$GBOARD_UID_GID" "$GBOARD_PREFS" 2>/dev/null || true
        chmod 0660 "$GBOARD_PREFS" 2>/dev/null || true
        [ -n "$GBOARD_CTX" ] && chcon "$GBOARD_CTX" "$GBOARD_PREFS" 2>/dev/null || restorecon "$GBOARD_PREFS" 2>/dev/null || true
    fi
fi

# 2. Turn off PMIC Tri-LED lights
for led in red green blue; do
    echo 0 > "/sys/class/leds/${led}/brightness" 2>/dev/null || true
done

# 3. Ensure /dev/nanodev0 and GPU device node permissions
if [ -e /dev/nanodev0 ]; then
    chown system:system /dev/nanodev0 2>/dev/null || true
    chmod 0664 /dev/nanodev0 2>/dev/null || true
fi
chmod 0666 /dev/kgsl-3d0 /dev/dma_heap/system /dev/dma_heap/qcom,system /dev/dri/renderD128 /dev/dri/card0 2>/dev/null || true

# 3b. Ensure Nanosic 8030 physical keyboard keepalive daemon is running
if [ -x /data/adb/sheng_boot/bin/sheng-kbd-keepalive ] && ! pgrep -f "/data/adb/sheng_boot/bin/sheng-kbd-keepalive" >/dev/null 2>&1; then
    /system/bin/setsid /system/bin/sh -c 'echo $$ > /sys/fs/cgroup/cgroup.procs 2>/dev/null || true; exec /data/adb/sheng_boot/bin/sheng-kbd-keepalive --debuglevel=2' </dev/null >/data/adb/sheng_boot/kbd_keepalive.log 2>&1 &
fi

# Ensure SELinux live policy rules are loaded (idempotent fallback)
MPOL="/data/adb/magisk/magiskpolicy"
[ -x "$MPOL" ] || MPOL="/system/bin/magiskpolicy"
if [ -x "$MPOL" ]; then
    "$MPOL" --live --magisk \
        "allow artd xposed_file { file dir } *" \
        "allow art_exec xposed_file { file dir } *" \
        "type_transition artd xposed_file process dex2oat" \
        "allow dex2oat su unix_stream_socket { connectto read write getattr getopt }" \
        "allow artd su unix_stream_socket { connectto read write getattr getopt }" \
        "allow system_server nano_device chr_file { ioctl read write getattr open }" \
        "allow vmlauncher_app adb_data_file file { read getattr open map execute }" \
        "allow vmlauncher_app system_file file { read getattr open map execute }" \
        2>/dev/null || true
    for d in /data/adb/modules/*; do
        [ -d "$d" ] && [ ! -f "$d/disable" ] && [ ! -f "$d/remove" ] || continue
        if [ -f "$d/sepolicy.rule" ]; then
            "$MPOL" --live --apply "$d/sepolicy.rule" 2>/dev/null || true
        fi
    done
    "$MPOL" --live \
        "allow vmlauncher_app { su magisk } unix_stream_socket { connectto read write getattr getopt setopt shutdown }" \
        "allow vmlauncher_app { su magisk } fd use" \
        "allow { su magisk } vmlauncher_app fd use" \
        "allow vmlauncher_app privapp_data_file dir { open read getattr search }" \
        "allow vmlauncher_app privapp_data_file sock_file { open read write getattr setattr }" \
        "allow mi_thermald vendor_sysfs_displayfeature dir search" \
        2>/dev/null || true
fi

# 3c. Post-boot thermal / VM / input-boost / hid_apple / cnss_diag tuning (Issue 1 & Issue 2 hot-apply)
[ -w /sys/module/hid_apple/parameters/fnmode ] && echo 2 > /sys/module/hid_apple/parameters/fnmode 2>/dev/null || true
[ -w /sys/module/hid_apple/parameters/iso_layout ] && echo 0 > /sys/module/hid_apple/parameters/iso_layout 2>/dev/null || true
[ -w /sys/devices/virtual/thermal/thermal_message/sconfig ] && echo 0 > /sys/devices/virtual/thermal/thermal_message/sconfig 2>/dev/null || true
[ -w /proc/sys/vm/swappiness ] && echo 15 > /proc/sys/vm/swappiness 2>/dev/null || true
[ -w /proc/sys/vm/page-cluster ] && echo 0 > /proc/sys/vm/page-cluster 2>/dev/null || true
[ -w /proc/sys/walt/input_boost/input_boost_freq ] && echo "1228800 0 0 1536000 0 0 0 0" > /proc/sys/walt/input_boost/input_boost_freq 2>/dev/null || true
[ -w /proc/sys/walt/input_boost/sched_boost_on_input ] && echo 0 > /proc/sys/walt/input_boost/sched_boost_on_input 2>/dev/null || true
[ -w /sys/devices/system/cpu/cpufreq/policy0/scaling_min_freq ] && echo 556800 > /sys/devices/system/cpu/cpufreq/policy0/scaling_min_freq 2>/dev/null || true
stop vendor.cas-hal-1-2 2>/dev/null || true
setprop persist.vendor.cnss_diag.enable false 2>/dev/null || true
stop vendor.cnss_diag 2>/dev/null || true
# Re-apply once after 20s so vendor init.kernel.post_boot / init.target.rc cannot overwrite page-cluster/swappiness/input_boost_freq/cnss_diag
/system/bin/setsid /system/bin/sh -c 'echo $$ > /sys/fs/cgroup/cgroup.procs 2>/dev/null || true; sleep 20; [ -w /sys/module/hid_apple/parameters/fnmode ] && echo 2 > /sys/module/hid_apple/parameters/fnmode 2>/dev/null || true; [ -w /sys/module/hid_apple/parameters/iso_layout ] && echo 0 > /sys/module/hid_apple/parameters/iso_layout 2>/dev/null || true; [ -w /sys/devices/virtual/thermal/thermal_message/sconfig ] && echo 0 > /sys/devices/virtual/thermal/thermal_message/sconfig 2>/dev/null || true; [ -w /proc/sys/vm/swappiness ] && echo 15 > /proc/sys/vm/swappiness 2>/dev/null || true; [ -w /proc/sys/vm/page-cluster ] && echo 0 > /proc/sys/vm/page-cluster 2>/dev/null || true; [ -w /proc/sys/walt/input_boost/input_boost_freq ] && echo "1228800 0 0 1536000 0 0 0 0" > /proc/sys/walt/input_boost/input_boost_freq 2>/dev/null || true; [ -w /proc/sys/walt/input_boost/sched_boost_on_input ] && echo 0 > /proc/sys/walt/input_boost/sched_boost_on_input 2>/dev/null || true; [ -w /sys/devices/system/cpu/cpufreq/policy0/scaling_min_freq ] && echo 556800 > /sys/devices/system/cpu/cpufreq/policy0/scaling_min_freq 2>/dev/null || true; stop vendor.cas-hal-1-2 2>/dev/null || true; setprop persist.vendor.cnss_diag.enable false 2>/dev/null || true; stop vendor.cnss_diag 2>/dev/null || true' </dev/null >/dev/null 2>&1 &

# 3d. Global prop hardening fallback, late ro.debuggable=0 after adbd is uid=0, & launch enabled Magisk module service.sh scripts
if command -v resetprop >/dev/null 2>&1; then
    resetprop -n ro.build.display.id OS2.0.211.0.VNXCNXM 2>/dev/null || true
    resetprop -n ro.build.version.security_patch 2026-11-05 2>/dev/null || true
    resetprop -n ro.vendor.build.security_patch 2026-11-05 2>/dev/null || true
    resetprop -n ro.force.debuggable 0 2>/dev/null || true
    resetprop -n ro.oem_unlock_supported 0 2>/dev/null || true
    resetprop -n ro.product.model 24018RPACC 2>/dev/null || true
    resetprop -n ro.product.model_for_attestation 24018RPACC 2>/dev/null || true
    resetprop -n ro.product.system.model 24018RPACC 2>/dev/null || true
    resetprop -n ro.product.product.model 24018RPACC 2>/dev/null || true
    resetprop -n ro.product.system_ext.model 24018RPACC 2>/dev/null || true
    resetprop -n ro.product.odm.model 24018RPACC 2>/dev/null || true
    resetprop -n ro.product.vendor.model 24018RPACC 2>/dev/null || true
    resetprop -n ro.boot.vbmeta.device_state locked 2>/dev/null || true
    resetprop -n ro.boot.veritymode enforcing 2>/dev/null || true
    resetprop -n ro.build.host builder 2>/dev/null || true
    resetprop -n ro.build.user builder 2>/dev/null || true
fi
# Ensure adbd is running as uid=0 before hiding ro.debuggable=0 from apps (preserves adb root)
setprop service.adb.root 1 2>/dev/null || true
_adbd_pid="$(pidof adbd 2>/dev/null | awk '{print $1}')"
if [ -z "$_adbd_pid" ] || ! grep -Eq '^Uid:[[:space:]]+0[[:space:]]+0[[:space:]]+0[[:space:]]+0' "/proc/$_adbd_pid/status" 2>/dev/null; then
    setprop ctl.restart adbd 2>/dev/null || true
fi
_adb_wait=0
_adb_root_ok=0
while [ "$_adb_wait" -lt 25 ]; do
    _adbd_pid="$(pidof adbd 2>/dev/null | awk '{print $1}')"
    if [ -n "$_adbd_pid" ] && grep -Eq '^Uid:[[:space:]]+0[[:space:]]+0[[:space:]]+0[[:space:]]+0' "/proc/$_adbd_pid/status" 2>/dev/null; then
        _adb_root_ok=1
        break
    fi
    _adb_wait=$((_adb_wait + 1))
    sleep 0.2
done
if [ "$_adb_root_ok" -eq 1 ] && command -v resetprop >/dev/null 2>&1; then
    resetprop -n ro.debuggable 0 2>/dev/null || true
    resetprop -n --delete service.adb.root 2>/dev/null || true
fi
unset _adb_wait _adb_root_ok _adbd_pid
if [ -d /data/user/0/com.google.android.gms ]; then
    setprop sys.user.0.ce_available true 2>/dev/null || true
fi
for d in /data/adb/modules/*; do
    [ -d "$d" ] && [ ! -f "$d/disable" ] && [ ! -f "$d/remove" ] || continue
    mod="$(basename "$d")"
    [ "$mod" = "zygisk_vector" ] && continue
    [ "$mod" = "tricky_store" ] && pgrep -f "TrickyStore" >/dev/null 2>&1 && continue
    if [ -f "$d/service.sh" ]; then
        /system/bin/setsid /system/bin/sh -c 'echo $$ > /sys/fs/cgroup/cgroup.procs 2>/dev/null || true; export PATH="/debug_ramdisk:/data/adb/magisk:$PATH" ZYGISK_ENABLED=0; exec /system/bin/sh "$1"' sh "$d/service.sh" </dev/null >/dev/null 2>&1 &
    fi
done

# 4. Ensure IDC and keylayout backups in /data/adb/sheng_idc and sync if missing
mkdir -p /data/adb/sheng_idc
mkdir -p /system/usr/idc 2>/dev/null || true
for idc in Vendor_15d9_Product_00a3.idc Vendor_15d9_Product_00a4.idc; do
    if [ ! -f "/system/usr/idc/$idc" ]; then
        if [ -f "/data/adb/sheng_idc/$idc" ]; then
            cp "/data/adb/sheng_idc/$idc" "/system/usr/idc/$idc" 2>/dev/null || true
        else
            printf "device.internal = 0\nkeyboard.orientationAware = 0\n" > "/system/usr/idc/$idc" 2>/dev/null || true
        fi
        chmod 0644 "/system/usr/idc/$idc" 2>/dev/null || true
    fi
    if [ ! -f "/data/adb/sheng_idc/$idc" ]; then
        if [ -f "/system/usr/idc/$idc" ]; then
            cp "/system/usr/idc/$idc" "/data/adb/sheng_idc/$idc" 2>/dev/null || true
        else
            printf "device.internal = 0\nkeyboard.orientationAware = 0\n" > "/data/adb/sheng_idc/$idc" 2>/dev/null || true
        fi
    fi
done

mkdir -p /system/usr/keylayout 2>/dev/null || true
for kl in Vendor_15d9_Product_00a3.kl Vendor_15d9_Product_00a4.kl; do
    if [ ! -f "/system/usr/keylayout/$kl" ] && [ -f "/data/adb/sheng_idc/$kl" ]; then
        cp "/data/adb/sheng_idc/$kl" "/system/usr/keylayout/$kl" 2>/dev/null || true
        chmod 0644 "/system/usr/keylayout/$kl" 2>/dev/null || true
    fi
    if [ ! -f "/data/adb/sheng_idc/$kl" ] && [ -f "/system/usr/keylayout/$kl" ]; then
        cp "/system/usr/keylayout/$kl" "/data/adb/sheng_idc/$kl" 2>/dev/null || true
    fi
done

# 5. Ensure loop mount of Debian rootfs
ROOT_DIR=/data/user/0/com.android.virtualization.terminal/files/linux
if [ -d "$ROOT_DIR" ]; then
    mkdir -p /mnt/deb
    grep -q " /mnt/deb " /proc/mounts || mount -o bind "$ROOT_DIR" /mnt/deb 2>/dev/null || true
fi

ROOT_PART="$ROOT_DIR/root_part"
if [ -f "$ROOT_PART" ]; then
    chcon u:object_r:media_rw_data_file:s0 "$ROOT_PART" 2>/dev/null || true
fi

if ! grep -q " /mnt/deb_root " /proc/mounts; then
    mkdir -p /mnt/deb_root
    BACKING_FILE=/mnt/deb/root_part
    [ -f "$BACKING_FILE" ] || BACKING_FILE="$ROOT_PART"

    LOOPDEV=$(losetup -j "$BACKING_FILE" 2>/dev/null | head -n 1 | cut -d: -f1)
    if [ -z "$LOOPDEV" ] && [ "$BACKING_FILE" != "$ROOT_PART" ]; then
        LOOPDEV=$(losetup -j "$ROOT_PART" 2>/dev/null | head -n 1 | cut -d: -f1)
    fi
    if [ -z "$LOOPDEV" ] && [ -f "$BACKING_FILE" ]; then
        LOOPDEV=$(losetup -f 2>/dev/null)
        if [ -n "$LOOPDEV" ]; then
            losetup "$LOOPDEV" "$BACKING_FILE" 2>/dev/null || true
        fi
    fi
    if [ -n "$LOOPDEV" ]; then
        for _dio_bin in /data/adb/sheng-extdisplay/sheng-winp-hotkey /system_ext/bin/sheng-winp-hotkey /system/bin/sheng-winp-hotkey; do
            if [ -x "$_dio_bin" ]; then
                "$_dio_bin" --loop-dio "$LOOPDEV" >/data/adb/sheng_boot/loop_dio.log 2>&1 && break || true
            fi
        done
        if [ -x /system/bin/e2fsck ]; then
            /system/bin/e2fsck -pf "$LOOPDEV" >/data/adb/sheng_boot/last_fsck.log 2>&1 || true
        fi
        mount -t ext4 -o rw,nodiscard,noatime,nodiratime "$LOOPDEV" /mnt/deb_root 2>/dev/null || true
    fi
else
    # If already mounted (e.g. hot re-run of 99-sheng-boot.sh), ensure nodiscard & loop dio=1
    mount -o remount,rw,nodiscard,noatime,nodiratime /mnt/deb_root 2>/dev/null || true
    _cur_loop=$(awk '$2=="/mnt/deb_root"{print $1; exit}' /proc/mounts 2>/dev/null || true)
    if [ -n "$_cur_loop" ] && [ -b "$_cur_loop" ]; then
        for _dio_bin in /data/adb/sheng-extdisplay/sheng-winp-hotkey /system_ext/bin/sheng-winp-hotkey /system/bin/sheng-winp-hotkey; do
            if [ -x "$_dio_bin" ]; then
                "$_dio_bin" --loop-dio "$_cur_loop" >/data/adb/sheng_boot/loop_dio.log 2>&1 && break || true
            fi
        done
    fi
fi

# Chroot mounts for Debian environment and local GUI stack
if grep -q " /mnt/deb_root " /proc/mounts; then
    mkdir -p /dev/shm /sys/fs/cgroup/sheng_linux_gui /dev/cpuset/sheng_linux_gui /dev/cpuctl/sheng_linux_gui /dev/cpuctl/sheng_linux_rt /mnt/deb_root/proc /mnt/deb_root/sys /mnt/deb_root/sys/fs/cgroup /mnt/deb_root/dev /mnt/deb_root/dev/pts /mnt/deb_root/dev/shm /mnt/deb_root/tmp /mnt/deb_root/sdcard /mnt/deb_root/run/sheng-hwc
    [ -w /sys/fs/cgroup/sheng_linux_gui/cgroup.freeze ] && echo 0 > /sys/fs/cgroup/sheng_linux_gui/cgroup.freeze 2>/dev/null || true
    [ -w /dev/cpuset/sheng_linux_gui/mems ] && { cat /dev/cpuset/top-app/mems 2>/dev/null || echo 0; } > /dev/cpuset/sheng_linux_gui/mems 2>/dev/null || true
    [ -w /dev/cpuset/sheng_linux_gui/cpus ] && echo 0-7 > /dev/cpuset/sheng_linux_gui/cpus 2>/dev/null || true
    grep -q " /dev/shm " /proc/mounts || mount -t tmpfs -o mode=1777,size=512m tmpfs /dev/shm 2>/dev/null || true
    grep -q " /mnt/deb_root/proc " /proc/mounts || mount -t proc proc /mnt/deb_root/proc 2>/dev/null || true
    grep -q " /mnt/deb_root/sys " /proc/mounts || mount -t sysfs sysfs /mnt/deb_root/sys 2>/dev/null || true
    if [ -d /sys/fs/cgroup ]; then
        mkdir -p /mnt/deb_root/sys/fs/cgroup 2>/dev/null || true
        grep -q " /mnt/deb_root/sys/fs/cgroup " /proc/mounts || mount -o bind /sys/fs/cgroup /mnt/deb_root/sys/fs/cgroup 2>/dev/null || true
    fi
    grep -q " /mnt/deb_root/dev " /proc/mounts || mount -o bind /dev /mnt/deb_root/dev 2>/dev/null || true
    grep -q " /mnt/deb_root/dev/pts " /proc/mounts || mount -t devpts devpts /mnt/deb_root/dev/pts 2>/dev/null || true
    grep -q " /mnt/deb_root/dev/shm " /proc/mounts || mount -t tmpfs -o mode=1777,size=1024m tmpfs /mnt/deb_root/dev/shm 2>/dev/null || true
    grep -q " /mnt/deb_root/tmp " /proc/mounts || mount -t tmpfs -o mode=1777,size=1024m tmpfs /mnt/deb_root/tmp 2>/dev/null || true
    if ! grep -q " /mnt/deb_root/run/sheng-hwc " /proc/mounts; then
        mount -t tmpfs -o rw,nosuid,nodev,noexec,mode=0777,size=16m tmpfs /mnt/deb_root/run/sheng-hwc 2>/dev/null || true
    fi
    if [ -d /data/media/0 ] && ! grep -q " /mnt/deb_root/sdcard " /proc/mounts; then
        mount -o bind /data/media/0 /mnt/deb_root/sdcard 2>/dev/null || true
    fi
    mkdir -p /mnt/deb_root/system/bin /mnt/deb_root/usr/lib/aarch64-linux-gnu /mnt/deb_root/usr/lib/aarch64-linux-gnu/dri /mnt/deb_root/usr/local/lib /mnt/deb_root/usr/local/bin /mnt/deb_root/usr/local/share/applications /mnt/deb_root/usr/local/share/sheng /mnt/deb_root/etc/vulkan/implicit_layer.d /mnt/deb_root/etc/dbus-1/system.d /mnt/deb_root/etc/polkit-1/rules.d /mnt/deb_root/etc/profile.d /mnt/deb_root/etc/zsh
    ln -sf /bin/bash /mnt/deb_root/system/bin/sh 2>/dev/null || true

    sync_deb_artifact() {
        src="$1"
        dst="$2"
        mode="$3"
        [ -s "$src" ] || return 0
        if [ ! -f "$dst" ] || ! cmp -s "$src" "$dst" 2>/dev/null; then
            tmp="${dst}.tmp.$$"
            cp "$src" "$tmp" 2>/dev/null && chown 0:0 "$tmp" 2>/dev/null && chmod "$mode" "$tmp" 2>/dev/null && mv -f "$tmp" "$dst" 2>/dev/null || rm -f "$tmp"
        else
            chown 0:0 "$dst" 2>/dev/null || true
            chmod "$mode" "$dst" 2>/dev/null || true
        fi
    }

    sync_deb_artifact /data/adb/sheng_boot/libvulkan_freedreno.so /mnt/deb_root/usr/lib/aarch64-linux-gnu/libvulkan_freedreno.so 0755
    sync_deb_artifact /data/adb/sheng_boot/libweston_local_vnc.so /mnt/deb_root/usr/local/lib/libweston_local_vnc.so 0755
    sync_deb_artifact /data/adb/sheng_boot/bin/kwin_wayland_sheng /mnt/deb_root/usr/local/bin/kwin_wayland_sheng 0755
    sync_deb_artifact /data/adb/sheng_boot/bin/sheng-input-mux /mnt/deb_root/usr/local/bin/sheng-input-mux 0755
    sync_deb_artifact /data/adb/sheng_boot/bin/sheng-kbd-keepalive /mnt/deb_root/usr/local/bin/sheng-kbd-keepalive 0755
    sync_deb_artifact /data/adb/sheng_boot/bin/sheng-pw-bridge /mnt/deb_root/usr/local/bin/sheng-pw-bridge 0755
    sync_deb_artifact /data/adb/sheng_boot/bin/libVkLayer_sheng_drm.so /mnt/deb_root/usr/local/lib/libVkLayer_sheng_drm.so 0755
    sync_deb_artifact /data/adb/sheng_boot/bin/libShengDrmSyncFix.so /mnt/deb_root/usr/local/lib/libShengDrmSyncFix.so 0755
    sync_deb_artifact /data/adb/sheng_boot/bin/msm_drm_drv_video.so /mnt/deb_root/usr/lib/aarch64-linux-gnu/dri/msm_drm_drv_video.so 0755
    sync_deb_artifact /data/adb/sheng_boot/bin/sheng_drm.json /mnt/deb_root/etc/vulkan/implicit_layer.d/sheng_drm.json 0644
    if [ -s /data/adb/sheng_boot/bin/sheng-dbus-bridge.py ]; then
        sync_deb_artifact /data/adb/sheng_boot/bin/sheng-dbus-bridge.py /mnt/deb_root/usr/local/bin/sheng-dbus-bridge 0755
    elif [ -s /data/adb/sheng_boot/bin/sheng-dbus-bridge ]; then
        sync_deb_artifact /data/adb/sheng_boot/bin/sheng-dbus-bridge /mnt/deb_root/usr/local/bin/sheng-dbus-bridge 0755
    fi
    sync_deb_artifact /data/adb/sheng_boot/bin/sheng-bridges.conf /mnt/deb_root/etc/dbus-1/system.d/sheng-bridges.conf 0644
    sync_deb_artifact /data/adb/sheng_boot/bin/50-sheng-droid.rules /mnt/deb_root/etc/polkit-1/rules.d/50-sheng-droid.rules 0644
    chown 0:988 /mnt/deb_root/etc/polkit-1/rules.d /mnt/deb_root/etc/polkit-1/rules.d/50-sheng-droid.rules 2>/dev/null || true
    chmod 0750 /mnt/deb_root/etc/polkit-1/rules.d 2>/dev/null || true
    sync_deb_artifact /data/adb/sheng_boot/start-sheng-gui.sh /mnt/deb_root/usr/local/bin/start-sheng-gui.sh 0755
    sync_deb_artifact /data/adb/sheng_boot/gpu_env.sh /mnt/deb_root/usr/local/share/sheng/gpu_env.sh 0644
    sync_deb_artifact /data/adb/sheng_boot/bin/sheng-google-chrome /mnt/deb_root/usr/local/bin/google-chrome-stable 0755
    sync_deb_artifact /data/adb/sheng_boot/bin/sheng-google-chrome /mnt/deb_root/usr/local/bin/google-chrome 0755
    sync_deb_artifact /data/adb/sheng_boot/bin/google-chrome.desktop /mnt/deb_root/usr/local/share/applications/google-chrome.desktop 0644
    sync_deb_artifact /data/adb/sheng_boot/bin/kitty_zoom_persist.py /mnt/deb_root/usr/local/share/sheng/kitty_zoom_persist.py 0644

    if [ -s /data/adb/sheng_boot/bin/sheng-google-chrome ]; then
        if [ ! -e /mnt/deb_root/usr/bin/google-chrome-stable.distrib ] && [ ! -L /mnt/deb_root/usr/bin/google-chrome-stable.distrib ] && \
           { [ -e /mnt/deb_root/usr/bin/google-chrome-stable ] || [ -L /mnt/deb_root/usr/bin/google-chrome-stable ]; } && \
           [ "$(readlink /mnt/deb_root/usr/bin/google-chrome-stable 2>/dev/null || true)" != "/usr/local/bin/google-chrome-stable" ] && \
           [ -x /mnt/deb_root/usr/bin/dpkg-divert ]; then
            /system/bin/chroot /mnt/deb_root /usr/bin/env PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin /usr/bin/dpkg-divert --local --rename --divert /usr/bin/google-chrome-stable.distrib --add /usr/bin/google-chrome-stable >/dev/null 2>&1 || true
        fi
        if [ "$(readlink /mnt/deb_root/usr/bin/google-chrome-stable 2>/dev/null || true)" != "/usr/local/bin/google-chrome-stable" ]; then
            ln -sf /usr/local/bin/google-chrome-stable /mnt/deb_root/usr/bin/google-chrome-stable 2>/dev/null || true
        fi
    fi

    if [ -s /data/adb/sheng_boot/bin/sheng-bwrap ]; then
        if [ ! -f /mnt/deb_root/usr/bin/bwrap.distrib ] && [ -x /mnt/deb_root/usr/bin/dpkg-divert ]; then
            /system/bin/chroot /mnt/deb_root /usr/bin/env PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin /usr/bin/dpkg-divert --local --rename --divert /usr/bin/bwrap.distrib --add /usr/bin/bwrap >/dev/null 2>&1 || true
        fi
        sync_deb_artifact /data/adb/sheng_boot/bin/sheng-bwrap /mnt/deb_root/usr/bin/bwrap 04755
    fi
    sync_deb_artifact /data/adb/sheng_boot/bin/sheng-codex /mnt/deb_root/usr/local/bin/codex 0755
    sync_deb_artifact /data/adb/sheng_boot/bin/sheng-codex-env.sh /mnt/deb_root/etc/profile.d/sheng-codex-env.sh 0644
    if [ -f /mnt/deb_root/etc/zsh/zshenv ] && ! grep -q "sheng-codex-env" /mnt/deb_root/etc/zsh/zshenv 2>/dev/null; then
        printf '%s\n' \
            '' \
            '# sheng-codex-env: ensure PATH and sanitized TMPDIR in non-interactive zsh' \
            'case ":${PATH:-}:" in' \
            '    *:/usr/bin:*) ;;' \
            '    *) PATH="/usr/local/bin:/usr/bin:/bin${PATH:+:$PATH}" ;;' \
            'esac' \
            'case "${TMPDIR:-}" in' \
            '    ""|/data/*) TMPDIR="/tmp" ;;' \
            '    *) [ -d "$TMPDIR" ] || TMPDIR="/tmp" ;;' \
            'esac' \
            'export TMPDIR' \
            'if [ -n "${HOME:-}" ] && [ -d "${HOME}/.local/bin" ]; then' \
            '    case ":${PATH:-}:" in' \
            '        *:"${HOME}/.local/bin":*) ;;' \
            '        *) PATH="${HOME}/.local/bin:${PATH}" ;;' \
            '    esac' \
            'fi' \
            'export PATH' >> /mnt/deb_root/etc/zsh/zshenv 2>/dev/null || true
    fi

    CODEX_CFG="/mnt/deb_root/home/droid/.codex/config.toml"
    if [ -f "$CODEX_CFG" ] && ! grep -Eq '^[[:space:]]*default_permissions[[:space:]]*=' "$CODEX_CFG" 2>/dev/null; then
        if grep -Eq '^[[:space:]]*sandbox_mode[[:space:]]*=[[:space:]]*["'\'']danger-full-access["'\'']' "$CODEX_CFG" 2>/dev/null; then
            CODEX_TMP="${CODEX_CFG}.tmp.$$"
            {
                printf 'default_permissions = ":danger-full-access"\n'
                cat "$CODEX_CFG"
            } > "$CODEX_TMP" 2>/dev/null && {
                if ! grep -Fq '[projects."/"]' "$CODEX_TMP" 2>/dev/null; then
                    printf '\n[projects."/"]\ntrust_level = "trusted"\n' >> "$CODEX_TMP"
                fi
                if ! grep -Fq '[projects."/home/droid"]' "$CODEX_TMP" 2>/dev/null; then
                    printf '\n[projects."/home/droid"]\ntrust_level = "trusted"\n' >> "$CODEX_TMP"
                fi
                chown 1000:100 "$CODEX_TMP" 2>/dev/null && chmod 0600 "$CODEX_TMP" 2>/dev/null && mv -f "$CODEX_TMP" "$CODEX_CFG" 2>/dev/null
            } || rm -f "$CODEX_TMP" 2>/dev/null || true
        fi
    fi

    chmod 0777 /mnt/deb_root/run/sheng-hwc 2>/dev/null || true
    chcon u:object_r:privapp_data_file:s0 /mnt/deb_root/run/sheng-hwc 2>/dev/null || true

    VM_APP_DIR="/data/user/0/com.android.virtualization.terminal"
    if [ -d "$VM_APP_DIR" ]; then
        VM_UID_GID="$(stat -c '%u:%g' "$VM_APP_DIR" 2>/dev/null || true)"
        VM_APP_CTX="$(stat -c '%C' "$VM_APP_DIR" 2>/dev/null || true)"
        if [ ! -d "$VM_APP_DIR/files" ]; then
            mkdir -p "$VM_APP_DIR/files"
            [ -n "$VM_UID_GID" ] && chown "$VM_UID_GID" "$VM_APP_DIR/files" 2>/dev/null || true
            chmod 0700 "$VM_APP_DIR/files" 2>/dev/null || true
            [ -n "$VM_APP_CTX" ] && chcon "$VM_APP_CTX" "$VM_APP_DIR/files" 2>/dev/null || true
        fi
        if [ -d "$VM_APP_DIR/files" ]; then
            mkdir -p "$VM_APP_DIR/files/ipc"
            [ -n "$VM_UID_GID" ] && chown "$VM_UID_GID" "$VM_APP_DIR/files/ipc" 2>/dev/null || true
            chmod 0777 "$VM_APP_DIR/files/ipc" 2>/dev/null || true
            chcon u:object_r:privapp_data_file:s0 "$VM_APP_DIR/files/ipc" 2>/dev/null || true
            if ! grep -q " $VM_APP_DIR/files/ipc " /proc/mounts; then
                mount -o bind /mnt/deb_root/run/sheng-hwc "$VM_APP_DIR/files/ipc" 2>/dev/null || true
            fi
            chcon u:object_r:privapp_data_file:s0 /mnt/deb_root/run/sheng-hwc "$VM_APP_DIR/files/ipc" 2>/dev/null || true
        fi
    fi

    if [ -s /data/adb/sheng_boot/bin/sheng_sysctrl_helper.jar ] && ! pgrep -f "[c]om.xiaomi.sheng.sysctrl.Main" >/dev/null 2>&1; then
        rm -f /mnt/deb_root/run/sheng-hwc/sysctrl.sock /mnt/deb_root/run/sheng-hwc/sysctrl_app.sock
        /system/bin/setsid /system/bin/sh -c 'echo $$ > /sys/fs/cgroup/cgroup.procs 2>/dev/null || true; export CLASSPATH=/data/adb/sheng_boot/bin/sheng_sysctrl_helper.jar; exec /system/bin/app_process /system/bin com.xiaomi.sheng.sysctrl.Main' </dev/null >/data/adb/sheng_boot/sysctrl.log 2>&1 &
        i=0
        while [ "$i" -lt 30 ]; do
            [ -S /mnt/deb_root/run/sheng-hwc/sysctrl.sock ] && [ -S /mnt/deb_root/run/sheng-hwc/sysctrl_app.sock ] && break
            i=$((i + 1))
            sleep 0.1
        done
    fi
    [ -S /mnt/deb_root/run/sheng-hwc/sysctrl.sock ] && chmod 0600 /mnt/deb_root/run/sheng-hwc/sysctrl.sock 2>/dev/null || true

    LINUX_AUTOSTART="$(getprop persist.sheng.linux.autostart 2>/dev/null || true)"
    if [ "$LINUX_AUTOSTART" = "1" ] && [ -x /mnt/deb_root/usr/local/bin/start-sheng-gui.sh ]; then
        SHENG_BACKEND="$(getprop persist.sheng.desktop.backend 2>/dev/null || true)"
        [ -n "$SHENG_BACKEND" ] || SHENG_BACKEND="wayland-hwc"
        /system/bin/setsid /system/bin/sh -c 'echo $$ > /sys/fs/cgroup/cgroup.procs 2>/dev/null || true; exec env -i PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin HOME=/root TMPDIR=/tmp SHELL=/bin/bash SHENG_DESKTOP_BACKEND="$1" chroot /mnt/deb_root /usr/local/bin/start-sheng-gui.sh --start' sh "$SHENG_BACKEND" </dev/null >/dev/null 2>&1 &
    else
        # User Decision A1: On-demand Linux launch (default persist.sheng.linux.autostart=0).
        touch /mnt/deb_root/tmp/sheng-desktop.stopped 2>/dev/null || true
    fi
fi

# 6. Global APEX bind mounts (MediaProvider, idempotent)
MEDIA_SRC=/data/local/tmp/MediaProvider.apk
MEDIA_DST1=/apex/com.android.mediaprovider/priv-app/MediaProvider@BP4A.251205.006/MediaProvider.apk
MEDIA_DST2=/apex/com.android.mediaprovider@361099999/priv-app/MediaProvider@BP4A.251205.006/MediaProvider.apk
MEDIA_HASH=""
if [ -f "$MEDIA_SRC" ]; then
    MEDIA_HASH=$(sha256sum "$MEDIA_SRC" 2>/dev/null | cut -d" " -f1)
    for dst in "$MEDIA_DST1" "$MEDIA_DST2"; do
        if [ -f "$dst" ] && ! grep -q " ${dst} " /proc/mounts; then
            DST_HASH=$(sha256sum "$dst" 2>/dev/null | cut -d" " -f1)
            if [ -z "$MEDIA_HASH" ] || [ "$DST_HASH" != "$MEDIA_HASH" ]; then
                mount -o bind "$MEDIA_SRC" "$dst" 2>/dev/null || true
            fi
        fi
    done
fi

# 7. Inject bind mounts into zygote64 namespace (synchronously in foreground)
attempt=1
while [ "$attempt" -le 15 ]; do
    ZPIDS=$(pidof zygote64 2>/dev/null)
    if [ -n "$ZPIDS" ]; then
        for ZPID in $ZPIDS; do
            if [ -d "/proc/$ZPID" ]; then
                if [ -f "$MEDIA_SRC" ]; then
                    for dst in "$MEDIA_DST1" "$MEDIA_DST2"; do
                        if [ -f "$dst" ] && ! grep -q " ${dst} " "/proc/$ZPID/mounts"; then
                            DST_HASH=$(nsenter -t "$ZPID" -m -- sha256sum "$dst" 2>/dev/null | cut -d" " -f1)
                            if [ -z "$MEDIA_HASH" ] || [ "$DST_HASH" != "$MEDIA_HASH" ]; then
                                nsenter -t "$ZPID" -m -- mount -o bind "$MEDIA_SRC" "$dst" 2>/dev/null || true
                            fi
                        fi
                    done
                fi
            fi
        done
        break
    fi
    attempt=$((attempt + 1))
    sleep 1
done

# 8. Start ttyd daemon on 127.0.0.1:7681 only when persist.sheng.linux.autostart=1
LINUX_AUTOSTART="$(getprop persist.sheng.linux.autostart 2>/dev/null || true)"
if [ "$LINUX_AUTOSTART" = "1" ] && [ -d /mnt/deb_root/etc/ttyd ] && [ -x /mnt/deb_root/usr/local/bin/ttyd ]; then
    if ! pgrep -x ttyd >/dev/null 2>&1; then
        start ttyd_daemon 2>/dev/null || true
        sleep 1
    fi
    if ! pgrep -x ttyd >/dev/null 2>&1; then
        /system/bin/setsid /system/bin/sh -c 'echo $$ > /sys/fs/cgroup/cgroup.procs 2>/dev/null || true; exec env PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin HOME=/root SHELL=/bin/bash chroot /mnt/deb_root /usr/local/bin/ttyd -S -C /etc/ttyd/server.crt -K /etc/ttyd/server.key -p 7681 -i 127.0.0.1 -W /bin/bash -l' </dev/null >/dev/null 2>&1 &
    fi
else
    stop ttyd_daemon 2>/dev/null || true
fi

# 9. Ensure Vector daemon and run privacy policy in background (escaped from sheng_boot PGID/cgroup)
/system/bin/setsid /system/bin/sh -c 'echo $$ > /sys/fs/cgroup/cgroup.procs 2>/dev/null || true; sleep 2; if ! pidof vectord >/dev/null 2>&1 && [ -f /data/adb/modules/zygisk_vector/service.sh ]; then sh /data/adb/modules/zygisk_vector/service.sh </dev/null >/dev/null 2>&1 || true; fi; sleep 3; exec /system/bin/sh /system/bin/apply_privacy_policy.sh' </dev/null >/dev/null 2>&1 &
sleep 0.2 2>/dev/null || sleep 1
SHENG_BOOT_EOF
    cp /data/adb/service.d/99-sheng-boot.sh /data/adb/sheng_boot/99-sheng-boot.sh
    chmod 0755 /data/adb/service.d/99-sheng-boot.sh /data/adb/sheng_boot/99-sheng-boot.sh
    chown 0:0 /data/adb/service.d/99-sheng-boot.sh /data/adb/sheng_boot/99-sheng-boot.sh
    chcon u:object_r:system_file:s0 /data/adb/sheng_boot /data/adb/service.d/99-sheng-boot.sh /data/adb/sheng_boot/99-sheng-boot.sh 2>/dev/null || true

    cat <<'SHENG_GUI_EOF' > /data/adb/sheng_boot/start-sheng-gui.sh
#!/bin/sh
# Host-to-chroot shim so invoking /data/adb/sheng_boot/start-sheng-gui.sh from Android works directly.
if [ -d /mnt/deb_root/usr/local/bin ] && [ -x /system/bin/app_process ]; then
    if [ -z "${SHENG_DESKTOP_BACKEND:-}" ]; then
        SHENG_DESKTOP_BACKEND="$(getprop persist.sheng.desktop.backend 2>/dev/null || true)"
    fi
    [ -n "${SHENG_DESKTOP_BACKEND:-}" ] || SHENG_DESKTOP_BACKEND="wayland-hwc"
    if [ -d /sys/fs/cgroup ]; then
        mkdir -p /sys/fs/cgroup/sheng_linux_gui /mnt/deb_root/sys/fs/cgroup 2>/dev/null || true
        grep -q " /mnt/deb_root/sys/fs/cgroup " /proc/mounts || mount -o bind /sys/fs/cgroup /mnt/deb_root/sys/fs/cgroup 2>/dev/null || true
    fi
    if [ -s /data/adb/sheng_boot/start-sheng-gui.sh ]; then
        if [ ! -f /mnt/deb_root/usr/local/bin/start-sheng-gui.sh ] || ! cmp -s /data/adb/sheng_boot/start-sheng-gui.sh /mnt/deb_root/usr/local/bin/start-sheng-gui.sh 2>/dev/null; then
            _tmp="/mnt/deb_root/usr/local/bin/start-sheng-gui.sh.tmp.$$"
            cp /data/adb/sheng_boot/start-sheng-gui.sh "$_tmp" 2>/dev/null && chmod 0755 "$_tmp" 2>/dev/null && chown 0:0 "$_tmp" 2>/dev/null && mv -f "$_tmp" /mnt/deb_root/usr/local/bin/start-sheng-gui.sh 2>/dev/null || rm -f "$_tmp"
        fi
    fi
    if [ -r /data/adb/sheng_boot/gpu_env.sh ]; then
        mkdir -p /mnt/deb_root/usr/local/share/sheng 2>/dev/null || true
        if [ ! -f /mnt/deb_root/usr/local/share/sheng/gpu_env.sh ] || ! cmp -s /data/adb/sheng_boot/gpu_env.sh /mnt/deb_root/usr/local/share/sheng/gpu_env.sh 2>/dev/null; then
            _tmp="/mnt/deb_root/usr/local/share/sheng/gpu_env.sh.tmp.$$"
            cp /data/adb/sheng_boot/gpu_env.sh "$_tmp" 2>/dev/null && chmod 0644 "$_tmp" 2>/dev/null && chown 0:0 "$_tmp" 2>/dev/null && mv -f "$_tmp" /mnt/deb_root/usr/local/share/sheng/gpu_env.sh 2>/dev/null || rm -f "$_tmp"
        fi
    fi
    if [ -d /dev/cpuset ]; then
        mkdir -p /dev/cpuset/sheng_linux_gui 2>/dev/null || true
        [ -w /dev/cpuset/sheng_linux_gui/mems ] && { cat /dev/cpuset/top-app/mems 2>/dev/null || echo 0; } > /dev/cpuset/sheng_linux_gui/mems 2>/dev/null || true
        [ -w /dev/cpuset/sheng_linux_gui/cpus ] && echo 0-7 > /dev/cpuset/sheng_linux_gui/cpus 2>/dev/null || true
    fi
    if [ -d /dev/cpuctl ]; then
        mkdir -p /dev/cpuctl/sheng_linux_gui /dev/cpuctl/sheng_linux_rt 2>/dev/null || true
    fi

    set_sheng_core_ctl() {
        _val="$1"
        for _c in cpu3 cpu7; do
            _p="/sys/devices/system/cpu/${_c}/core_ctl/enable"
            [ -w "$_p" ] && printf '%s\n' "$_val" > "$_p" 2>/dev/null || true
        done
    }

    _host_action=""
    for _ha in "$@"; do
        case "$_ha" in
            --stop|stop|--stop-all|stop-all) _host_action="stop" ;;
            --start|start|--restart|restart|--restart-plasma|restart-plasma) _host_action="start_or_restart" ;;
            --start-ttyd|start-ttyd) _host_action="start_ttyd" ;;
        esac
    done

    if [ "$_host_action" = "stop" ]; then
        [ -w /sys/fs/cgroup/sheng_linux_gui/cgroup.freeze ] && echo 0 > /sys/fs/cgroup/sheng_linux_gui/cgroup.freeze 2>/dev/null || true
        stop ttyd_daemon 2>/dev/null || true
        touch /mnt/deb_root/tmp/sheng-desktop.stopped 2>/dev/null || true
        env -i \
            PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin \
            HOME=/root TMPDIR=/tmp SHELL=/bin/bash \
            SHENG_DESKTOP_BACKEND="$SHENG_DESKTOP_BACKEND" \
            chroot /mnt/deb_root /usr/local/bin/start-sheng-gui.sh --stop-inner >/dev/null 2>&1 || true

        # Host-side chroot sweep: cleanly terminate any remaining processes rooted at /mnt/deb_root
        _found=0
        for _r in /proc/[0-9]*/root; do
            _p="${_r#/proc/}"
            _p="${_p%/root}"
            [ "$_p" = "1" ] || [ "$_p" = "$$" ] && continue
            _target="$(readlink "$_r" 2>/dev/null || true)"
            if [ "$_target" = "/mnt/deb_root" ]; then
                kill -TERM "$_p" 2>/dev/null || true
                _found=1
            fi
        done
        if [ "$_found" -eq 1 ]; then
            sleep 0.6
            for _r in /proc/[0-9]*/root; do
                _p="${_r#/proc/}"
                _p="${_p%/root}"
                [ "$_p" = "1" ] || [ "$_p" = "$$" ] && continue
                _target="$(readlink "$_r" 2>/dev/null || true)"
                if [ "$_target" = "/mnt/deb_root" ]; then
                    kill -KILL "$_p" 2>/dev/null || true
                fi
            done
        fi

        umount -l /mnt/deb_root/dev/rfkill 2>/dev/null || true
        rm -f /mnt/deb_root/run/sheng-hwc/display.sock \
              /mnt/deb_root/run/sheng-hwc/input.sock \
              /mnt/deb_root/run/sheng-hwc/audio.sock \
              /mnt/deb_root/tmp/xdg-runtime-droid/wayland-* \
              /mnt/deb_root/tmp/xdg-runtime-droid/bus \
              /mnt/deb_root/run/dbus/pid \
              /mnt/deb_root/run/dbus/system_bus_socket \
              /mnt/deb_root/tmp/.X11-unix/X0 /mnt/deb_root/tmp/.X0-lock \
              /mnt/deb_root/tmp/.X11-unix/X1 /mnt/deb_root/tmp/.X1-lock \
              /mnt/deb_root/tmp/pulse-socket \
              /mnt/deb_root/tmp/sheng-ttyd.pid \
              /mnt/deb_root/tmp/sheng-desktop-supervisor.pid 2>/dev/null || true
        set_sheng_core_ctl 1
        sync 2>/dev/null || true
        echo "Linux subsystem stopped"
        exit 0
    fi

    if [ "$_host_action" = "start_or_restart" ]; then
        set_sheng_core_ctl 0
        [ -w /sys/fs/cgroup/sheng_linux_gui/cgroup.freeze ] && echo 0 > /sys/fs/cgroup/sheng_linux_gui/cgroup.freeze 2>/dev/null || true
    elif [ "$_host_action" = "start_ttyd" ]; then
        set_sheng_core_ctl 0
    fi

    if [ -x /data/adb/sheng_boot/bin/sheng-kbd-keepalive ] && ! pgrep -f "/data/adb/sheng_boot/bin/sheng-kbd-keepalive" >/dev/null 2>&1; then
        /system/bin/setsid /system/bin/sh -c 'echo $$ > /sys/fs/cgroup/cgroup.procs 2>/dev/null || true; exec /data/adb/sheng_boot/bin/sheng-kbd-keepalive --debuglevel=2' </dev/null >/data/adb/sheng_boot/kbd_keepalive.log 2>&1 &
    fi
    exec env -i \
        PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin \
        HOME=/root TMPDIR=/tmp SHELL=/bin/bash \
        SHENG_DESKTOP_BACKEND="$SHENG_DESKTOP_BACKEND" \
        chroot /mnt/deb_root /usr/local/bin/start-sheng-gui.sh "$@"
fi

[ -w /sys/fs/cgroup/cgroup.procs ] && echo $$ > /sys/fs/cgroup/cgroup.procs 2>/dev/null || true
umask 0002

export PATH="/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin"
export LANG="zh_CN.UTF-8"

if [ -z "${SHENG_DESKTOP_BACKEND:-}" ] && [ -r /etc/sheng-desktop-backend ]; then
    SHENG_DESKTOP_BACKEND=$(tr -d ' \t\r\n' </etc/sheng-desktop-backend 2>/dev/null || true)
fi
SHENG_DESKTOP_BACKEND="${SHENG_DESKTOP_BACKEND:-wayland-hwc}"

STOP_FLAG="/tmp/sheng-desktop.stopped"
SUP_PID_FILE="/tmp/sheng-desktop-supervisor.pid"
GUI_CGROUP_DIR="/sys/fs/cgroup/sheng_linux_gui"
GUI_CGROUP_PROCS="${GUI_CGROUP_DIR}/cgroup.procs"
GUI_CGROUP_FREEZE="${GUI_CGROUP_DIR}/cgroup.freeze"

ensure_gui_cgroup() {
    if [ -d /sys/fs/cgroup ]; then
        mkdir -p "$GUI_CGROUP_DIR" 2>/dev/null || true
        [ -w "$GUI_CGROUP_FREEZE" ] && echo 0 > "$GUI_CGROUP_FREEZE" 2>/dev/null || true
    fi
}

set_sheng_core_ctl() {
    _val="$1"
    for _c in cpu3 cpu7; do
        _p="/sys/devices/system/cpu/${_c}/core_ctl/enable"
        [ -w "$_p" ] && printf '%s\n' "$_val" > "$_p" 2>/dev/null || true
    done
}

is_gui_cgroup_frozen() {
    [ -r "$GUI_CGROUP_FREEZE" ] && [ "$(cat "$GUI_CGROUP_FREEZE" 2>/dev/null || echo 0)" = "1" ]
}

ACTION="start"
JSON_OUT=0
for _arg in "$@"; do
    case "$_arg" in
        --start|start) ACTION="start" ;;
        --start-ttyd|start-ttyd) ACTION="start-ttyd" ;;
        --restart|restart) ACTION="restart" ;;
        --stop|stop|--stop-all|stop-all) ACTION="stop" ;;
        --stop-inner) ACTION="stop-inner" ;;
        --status|status) ACTION="status" ;;
        --restart-plasma|restart-plasma) ACTION="restart-plasma" ;;
        --supervisor) ACTION="supervisor" ;;
        --json) JSON_OUT=1 ;;
    esac
done

write_if_changed() {
    _dst="$1"
    _mode="$2"
    _tmp="${_dst}.tmp.$$"
    cat > "$_tmp"
    if [ ! -f "$_dst" ] || ! cmp -s "$_tmp" "$_dst" 2>/dev/null; then
        mv -f "$_tmp" "$_dst"
    else
        rm -f "$_tmp"
    fi
    chmod "$_mode" "$_dst" 2>/dev/null || true
    chown 0:0 "$_dst" 2>/dev/null || true
}

install_desktop_tools() {
    mkdir -p /usr/local/bin /usr/share/applications

    write_if_changed /usr/local/bin/sheng-desktop 0755 <<'SHENG_DESKTOP_CLI_EOF'
#!/bin/sh
set -u
CMD="${1:-status}"
if [ "$(id -u)" -eq 0 ]; then
    case "$CMD" in
        restart|start|stop|restart-plasma)
            exec /usr/local/bin/start-sheng-gui.sh "--$CMD"
            ;;
        restart-kwin)
            exec /usr/local/bin/start-sheng-gui.sh --restart
            ;;
        status)
            shift || true
            exec /usr/local/bin/start-sheng-gui.sh --status "$@"
            ;;
        logs)
            for _lf in /tmp/sheng-desktop-supervisor.log /tmp/kwin-wayland.log /tmp/plasma-session.log /tmp/sheng-dbus-bridge.log /tmp/sheng-input-mux.log; do
                if [ -r "$_lf" ]; then
                    echo "=== $_lf ==="
                    tail -n 25 "$_lf" 2>/dev/null || true
                fi
            done
            exit 0
            ;;
        *)
            echo "Usage: sheng-desktop {restart|start|stop|status|restart-kwin|restart-plasma|logs}" >&2
            exit 2
            ;;
    esac
else
    export XDG_RUNTIME_DIR="${XDG_RUNTIME_DIR:-/tmp/xdg-runtime-droid}"
    export DBUS_SESSION_BUS_ADDRESS="${DBUS_SESSION_BUS_ADDRESS:-unix:path=/tmp/xdg-runtime-droid/bus}"
    export WAYLAND_DISPLAY="${WAYLAND_DISPLAY:-wayland-0}"
    call_desktop_dbus() {
        _method="$1"
        _timeout="$2"
        _reply=$(dbus-send --system --print-reply --reply-timeout="$_timeout" \
            --dest=org.xiaomi.Sheng.Desktop /org/xiaomi/Sheng/Desktop \
            "org.xiaomi.Sheng.Desktop.${_method}" 2>&1)
        _rc=$?
        printf '%s\n' "$_reply"
        if [ "$_rc" -ne 0 ] || printf '%s\n' "$_reply" | grep -q 'boolean false'; then
            return 1
        fi
        return 0
    }
    case "$CMD" in
        restart|start|restart-kwin)
            call_desktop_dbus Restart 45000 || exit 1
            exit 0
            ;;
        stop)
            call_desktop_dbus Stop 30000 || exit 1
            exit 0
            ;;
        restart-plasma)
            call_desktop_dbus RestartPlasma 35000 || exit 1
            exit 0
            ;;
        status)
            exec dbus-send --system --print-reply \
                --dest=org.xiaomi.Sheng.Desktop /org/xiaomi/Sheng/Desktop \
                org.xiaomi.Sheng.Desktop.Status
            ;;
        logs)
            for _lf in /tmp/sheng-desktop-supervisor.log /tmp/kwin-wayland.log /tmp/plasma-session.log /tmp/sheng-dbus-bridge.log /tmp/sheng-input-mux.log; do
                if [ -r "$_lf" ]; then
                    echo "=== $_lf ==="
                    tail -n 25 "$_lf" 2>/dev/null || true
                fi
            done
            exit 0
            ;;
        *)
            echo "Usage: sheng-desktop {restart|start|stop|status|restart-kwin|restart-plasma|logs}" >&2
            exit 2
            ;;
    esac
fi
SHENG_DESKTOP_CLI_EOF

    write_if_changed /usr/share/applications/sheng-desktop-restart.desktop 0644 <<'SHENG_DESKTOP_APP_EOF'
[Desktop Entry]
Version=1.0
Type=Application
Name=Restart Desktop
Name[zh_CN]=重启桌面
Comment=Restart KDE Wayland compositor and Plasma desktop
Comment[zh_CN]=重启 KDE Wayland 合成器与 Plasma 桌面
Exec=/usr/local/bin/sheng-desktop restart
Icon=system-reboot
Terminal=false
StartupNotify=false
Categories=System;Utility;
SHENG_DESKTOP_APP_EOF

    write_if_changed /usr/share/applications/sheng-desktop-stop.desktop 0644 <<'SHENG_DESKTOP_STOP_APP_EOF'
[Desktop Entry]
Version=1.0
Type=Application
Name=Shut Down Linux
Name[zh_CN]=关闭 Linux
Comment=Shut down Linux desktop and background services
Comment[zh_CN]=关闭 Linux 桌面与全部后台服务以释放内存并省电
Exec=/usr/local/bin/sheng-desktop stop
Icon=system-shutdown
Terminal=false
StartupNotify=false
Categories=System;Utility;
SHENG_DESKTOP_STOP_APP_EOF

    write_if_changed /usr/local/bin/systemctl 0755 <<'SHENG_SYSCTL_WRAP_EOF'
#!/bin/sh
# Apt/dpkg-safe systemctl wrapper for Sheng chroot services.
if [ -n "${DPKG_MAINTSCRIPT_PACKAGE:-}" ]; then
    exec /usr/bin/systemctl "$@"
fi

for _a in "$@"; do
    case "$_a" in
        --root=*|--root|-r|--version|-h|--help)
            exec /usr/bin/systemctl "$@"
            ;;
        enable|disable|is-enabled|mask|unmask|preset|reenable)
            exec /usr/bin/systemctl "$@"
            ;;
    esac
done

ACTION=""
QUIET=0
UNITS=""
for _a in "$@"; do
    case "$_a" in
        --quiet|-q) QUIET=1 ;;
        --user|--system|--no-pager|--full|-l|--now|--plain|--no-legend|-a|--all) ;;
        -*)
            exec /usr/bin/systemctl "$@"
            ;;
        *)
            if [ -z "$ACTION" ]; then
                ACTION="$_a"
            else
                UNITS="$UNITS $_a"
            fi
            ;;
    esac
done

norm_unit() {
    printf '%s' "${1%.service}"
}

is_managed_unit() {
    case "$(norm_unit "$1")" in
        sheng-desktop|display-manager|plasma-kwin_wayland|plasma-plasmashell|pipewire|pipewire-pulse|wireplumber|fcitx5|dbus|sheng-dbus-bridge|ttyd|ssh|sshd)
            return 0
            ;;
        *)
            return 1
            ;;
    esac
}

run_as_droid_bg() {
    _log="$1"
    shift
    if [ "$(id -u)" -eq 0 ]; then
        nohup setpriv --reuid=1000 --regid=100 --init-groups env -i \
            PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin \
            HOME=/home/droid USER=droid LOGNAME=droid LANG=zh_CN.UTF-8 \
            TMPDIR=/tmp XDG_RUNTIME_DIR=/tmp/xdg-runtime-droid \
            DBUS_SESSION_BUS_ADDRESS=unix:path=/tmp/xdg-runtime-droid/bus \
            WAYLAND_DISPLAY=wayland-0 DISPLAY=:0 \
            ENABLE_SHENG_DRM_LAYER=1 \
            VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/freedreno_icd.json \
            MESA_LOADER_DRIVER_OVERRIDE=zink \
            QT_QPA_PLATFORM=wayland \
            GTK_IM_MODULE=fcitx QT_IM_MODULE=fcitx XMODIFIERS=@im=fcitx SDL_IM_MODULE=fcitx \
            "$@" </dev/null >"$_log" 2>&1 &
    else
        nohup env XDG_RUNTIME_DIR=/tmp/xdg-runtime-droid \
            DBUS_SESSION_BUS_ADDRESS=unix:path=/tmp/xdg-runtime-droid/bus \
            WAYLAND_DISPLAY=wayland-0 DISPLAY=:0 \
            "$@" </dev/null >"$_log" 2>&1 &
    fi
}

unit_pid() {
    case "$(norm_unit "$1")" in
        sheng-desktop|display-manager)
            pgrep -u droid -f "/usr/local/bin/kwin_wayland_sheng" 2>/dev/null | head -n 1
            ;;
        plasma-kwin_wayland)
            pgrep -u droid -f "/usr/local/bin/kwin_wayland_sheng" 2>/dev/null | head -n 1
            ;;
        plasma-plasmashell)
            pgrep -u droid -x plasmashell 2>/dev/null | head -n 1
            ;;
        pipewire)
            pgrep -u droid -x pipewire 2>/dev/null | head -n 1
            ;;
        pipewire-pulse)
            pgrep -u droid -x pipewire-pulse 2>/dev/null | head -n 1
            ;;
        wireplumber)
            pgrep -u droid -x wireplumber 2>/dev/null | head -n 1
            ;;
        fcitx5)
            pgrep -u droid -x fcitx5 2>/dev/null | head -n 1
            ;;
        dbus)
            pgrep -f "dbus-daemon --system" 2>/dev/null | head -n 1
            ;;
        sheng-dbus-bridge)
            pgrep -f "/usr/local/bin/sheng-dbus-bridge" 2>/dev/null | head -n 1
            ;;
        ttyd)
            pgrep -x ttyd 2>/dev/null | head -n 1
            ;;
        ssh|sshd)
            pgrep -x sshd 2>/dev/null | head -n 1
            ;;
    esac
}

unit_action() {
    _u="$(norm_unit "$1")"
    _cmd="$2"
    case "$_u:$_cmd" in
        sheng-desktop:start|display-manager:start)
            /usr/local/bin/sheng-desktop start >/dev/null
            ;;
        sheng-desktop:stop|display-manager:stop)
            /usr/local/bin/sheng-desktop stop >/dev/null
            ;;
        sheng-desktop:restart|display-manager:restart|sheng-desktop:reload|display-manager:reload)
            /usr/local/bin/sheng-desktop restart >/dev/null
            ;;
        plasma-kwin_wayland:start)
            [ -n "$(unit_pid plasma-kwin_wayland)" ] || /usr/local/bin/sheng-desktop start >/dev/null
            ;;
        plasma-kwin_wayland:stop)
            pkill -u droid -f "/usr/local/bin/kwin_wayland_sheng" >/dev/null 2>&1 || true
            ;;
        plasma-kwin_wayland:restart|plasma-kwin_wayland:reload)
            /usr/local/bin/sheng-desktop restart >/dev/null
            ;;
        plasma-plasmashell:start|plasma-plasmashell:restart|plasma-plasmashell:reload)
            /usr/local/bin/sheng-desktop restart-plasma >/dev/null
            ;;
        plasma-plasmashell:stop)
            pkill -u droid -x plasmashell >/dev/null 2>&1 || true
            ;;
        pipewire:start)
            [ -n "$(unit_pid pipewire)" ] || {
                rm -f /tmp/xdg-runtime-droid/pipewire-0 /tmp/xdg-runtime-droid/pipewire-0.lock
                run_as_droid_bg /tmp/pipewire.log /usr/bin/pipewire
            }
            ;;
        pipewire:stop)
            pkill -u droid -x pipewire >/dev/null 2>&1 || true
            ;;
        pipewire:restart)
            unit_action pipewire stop
            sleep 0.3
            unit_action pipewire start
            ;;
        pipewire-pulse:start)
            [ -n "$(unit_pid pipewire-pulse)" ] || {
                rm -f /tmp/xdg-runtime-droid/pulse/native /tmp/xdg-runtime-droid/pulse/pid
                run_as_droid_bg /tmp/pipewire-pulse.log /usr/bin/pipewire-pulse
            }
            ;;
        pipewire-pulse:stop)
            pkill -u droid -x pipewire-pulse >/dev/null 2>&1 || true
            ;;
        pipewire-pulse:restart)
            unit_action pipewire-pulse stop
            sleep 0.3
            unit_action pipewire-pulse start
            ;;
        wireplumber:start)
            [ -n "$(unit_pid wireplumber)" ] || run_as_droid_bg /tmp/wireplumber.log /usr/bin/wireplumber
            ;;
        wireplumber:stop)
            pkill -u droid -x wireplumber >/dev/null 2>&1 || true
            ;;
        wireplumber:restart)
            unit_action wireplumber stop
            sleep 0.3
            unit_action wireplumber start
            ;;
        fcitx5:start)
            [ -n "$(unit_pid fcitx5)" ] || run_as_droid_bg /tmp/fcitx5.log /usr/bin/fcitx5 -d -r
            ;;
        fcitx5:stop)
            pkill -u droid -x fcitx5 >/dev/null 2>&1 || true
            ;;
        fcitx5:restart)
            unit_action fcitx5 stop
            sleep 0.3
            unit_action fcitx5 start
            ;;
        dbus:start)
            if [ ! -S /run/dbus/system_bus_socket ] || [ -z "$(unit_pid dbus)" ]; then
                mkdir -p -m 0755 /run/dbus
                rm -f /run/dbus/pid /run/dbus/system_bus_socket
                dbus-daemon --system --fork >/tmp/dbus-system.log 2>&1
            fi
            ;;
        dbus:stop)
            pkill -f "dbus-daemon --system" >/dev/null 2>&1 || true
            ;;
        dbus:restart|dbus:reload)
            if [ "$_cmd" = "reload" ]; then
                dbus-send --system --type=method_call --dest=org.freedesktop.DBus /org/freedesktop/DBus org.freedesktop.DBus.ReloadConfig >/dev/null 2>&1 || true
            else
                unit_action dbus stop
                sleep 0.3
                unit_action dbus start
            fi
            ;;
        sheng-dbus-bridge:start)
            [ -n "$(unit_pid sheng-dbus-bridge)" ] || nohup env -i \
                PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin \
                HOME=/root LANG=zh_CN.UTF-8 TMPDIR=/tmp \
                DBUS_SYSTEM_BUS_ADDRESS=unix:path=/run/dbus/system_bus_socket \
                /usr/local/bin/sheng-dbus-bridge </dev/null >/tmp/sheng-dbus-bridge.log 2>&1 &
            ;;
        sheng-dbus-bridge:stop)
            pkill -f "/usr/local/bin/sheng-dbus-bridge" >/dev/null 2>&1 || true
            ;;
        sheng-dbus-bridge:restart)
            unit_action sheng-dbus-bridge stop
            sleep 0.3
            unit_action sheng-dbus-bridge start
            ;;
        ttyd:start)
            [ -n "$(unit_pid ttyd)" ] || nohup /usr/local/bin/ttyd -S -C /etc/ttyd/server.crt -K /etc/ttyd/server.key -p 7681 -i 127.0.0.1 -W /bin/bash -l </dev/null >/tmp/ttyd.log 2>&1 &
            ;;
        ttyd:stop)
            pkill -x ttyd >/dev/null 2>&1 || true
            ;;
        ttyd:restart)
            unit_action ttyd stop
            sleep 0.3
            unit_action ttyd start
            ;;
        ssh:start|sshd:start)
            if [ -x /etc/init.d/ssh ]; then
                /etc/init.d/ssh start >/dev/null
            else
                mkdir -p -m 0755 /run/sshd
                /usr/sbin/sshd
            fi
            ;;
        ssh:stop|sshd:stop)
            if [ -x /etc/init.d/ssh ]; then
                /etc/init.d/ssh stop >/dev/null
            else
                pkill -x sshd >/dev/null 2>&1 || true
            fi
            ;;
        ssh:restart|sshd:restart|ssh:reload|sshd:reload)
            if [ -x /etc/init.d/ssh ]; then
                /etc/init.d/ssh restart >/dev/null
            else
                unit_action ssh stop
                sleep 0.3
                unit_action ssh start
            fi
            ;;
    esac
}

if [ -z "$ACTION" ] || [ "$ACTION" = "list-units" ]; then
    if [ -d /run/systemd/system ]; then
        exec /usr/bin/systemctl "$@"
    fi
    printf '%-30s %-7s %-7s %-8s %s\n' "UNIT" "LOAD" "ACTIVE" "SUB" "DESCRIPTION"
    for _u in sheng-desktop display-manager plasma-kwin_wayland plasma-plasmashell pipewire pipewire-pulse wireplumber fcitx5 dbus sheng-dbus-bridge ttyd ssh; do
        _pid="$(unit_pid "$_u")"
        if [ -n "$_pid" ]; then
            printf '%-30s %-7s %-7s %-8s %s\n' "${_u}.service" "loaded" "active" "running" "Sheng chroot service (pid $_pid)"
        else
            printf '%-30s %-7s %-7s %-8s %s\n' "${_u}.service" "loaded" "inactive" "dead" "Sheng chroot service"
        fi
    done
    exit 0
fi

if [ "$ACTION" = "poweroff" ] || [ "$ACTION" = "halt" ]; then
    exec /usr/local/bin/sheng-desktop stop
fi
if [ "$ACTION" = "reboot" ]; then
    exec /usr/local/bin/sheng-desktop restart
fi

if [ -z "$UNITS" ]; then
    exec /usr/bin/systemctl "$@"
fi

for _u in $UNITS; do
    if ! is_managed_unit "$_u"; then
        exec /usr/bin/systemctl "$@"
    fi
done

_exit=0
for _u in $UNITS; do
    _name="$(norm_unit "$_u")"
    _pid="$(unit_pid "$_name")"
    case "$ACTION" in
        is-active)
            if [ -n "$_pid" ]; then
                [ "$QUIET" -eq 1 ] || echo "active"
            else
                [ "$QUIET" -eq 1 ] || echo "inactive"
                _exit=3
            fi
            ;;
        is-failed)
            [ "$QUIET" -eq 1 ] || echo "inactive"
            ;;
        status|show)
            if [ "$ACTION" = "show" ]; then
                if [ -n "$_pid" ]; then
                    echo "Id=${_name}.service"
                    echo "ActiveState=active"
                    echo "SubState=running"
                    echo "MainPID=${_pid}"
                else
                    echo "Id=${_name}.service"
                    echo "ActiveState=inactive"
                    echo "SubState=dead"
                    echo "MainPID=0"
                fi
            else
                if [ -n "$_pid" ]; then
                    echo "● ${_name}.service - Sheng managed service"
                    echo "     Loaded: loaded (chroot wrapper)"
                    echo "     Active: active (running)"
                    echo "   Main PID: ${_pid}"
                else
                    echo "○ ${_name}.service - Sheng managed service"
                    echo "     Loaded: loaded (chroot wrapper)"
                    echo "     Active: inactive (dead)"
                    _exit=3
                fi
            fi
            ;;
        start|stop|restart|reload)
            unit_action "$_name" "$ACTION" || _exit=$?
            ;;
        *)
            exec /usr/bin/systemctl "$@"
            ;;
    esac
done
exit $_exit
SHENG_SYSCTL_WRAP_EOF
}

init_common_dirs_and_configs() {
    mkdir -p -m 1777 /tmp/.X11-unix /tmp/.ICE-unix
    mkdir -p -m 0755 /run/dbus /run/user /run/sshd
    mkdir -p -m 0777 /run/sheng-hwc
    chmod 0777 /run/sheng-hwc 2>/dev/null || true
    mkdir -p -m 0700 /tmp/xdg-runtime-droid
    chown 1000:100 /tmp/xdg-runtime-droid
    if [ ! -L /run/user/1000 ] || [ "$(readlink /run/user/1000 2>/dev/null || true)" != "/tmp/xdg-runtime-droid" ]; then
        rm -rf /run/user/1000
        ln -sfn /tmp/xdg-runtime-droid /run/user/1000
    fi

    mkdir -p /home/droid/.config /home/droid/.local/share/kwalletd /etc/profile.d
    chown 1000:100 /home/droid/.config /home/droid/.local /home/droid/.local/share /home/droid/.local/share/kwalletd 2>/dev/null || true
    chmod 0700 /home/droid/.local/share/kwalletd 2>/dev/null || true

    SHENG_DESKTOP_BACKEND="$SHENG_DESKTOP_BACKEND" python3 - <<'PY_CFG_EOF'
import json
import math
import os

uid, gid = 1000, 100
cfg_dir = "/home/droid/.config"
backend = os.environ.get("SHENG_DESKTOP_BACKEND", "wayland-hwc")


def ensure_droid_dir(dirpath: str, mode: int = 0o755) -> None:
    if not dirpath:
        return
    norm = os.path.normpath(dirpath)
    if norm == "/home/droid" or norm.startswith("/home/droid/"):
        rel = os.path.relpath(norm, "/home/droid")
        cur = "/home/droid"
        if not os.path.isdir(cur):
            os.makedirs(cur, mode=0o755, exist_ok=True)
            os.chown(cur, uid, gid)
        if rel != ".":
            for part in rel.split(os.sep):
                cur = os.path.join(cur, part)
                created = not os.path.isdir(cur)
                if created:
                    os.makedirs(cur, mode=mode, exist_ok=True)
                try:
                    st = os.stat(cur)
                    if created or st.st_uid != uid or st.st_gid != gid:
                        os.chown(cur, uid, gid)
                except OSError:
                    pass
    else:
        os.makedirs(norm, mode=mode, exist_ok=True)


def _ensure_droid_owner(path: str) -> None:
    if not os.path.exists(path):
        return
    try:
        st = os.stat(path)
        if st.st_uid != uid or st.st_gid != gid:
            os.chown(path, uid, gid)
    except OSError:
        pass


def _write_if_changed(path: str, content: str, mode: int = 0o644) -> None:
    ensure_droid_dir(os.path.dirname(path))
    old = None
    if os.path.exists(path):
        try:
            with open(path, "r", encoding="utf-8", errors="replace") as f:
                old = f.read()
        except OSError:
            old = None
    if old != content:
        tmp = f"{path}.tmp.{os.getpid()}"
        with open(tmp, "w", encoding="utf-8") as f:
            f.write(content)
        os.chmod(tmp, mode)
        os.chown(tmp, uid, gid)
        os.replace(tmp, path)
    else:
        os.chmod(path, mode)
        os.chown(path, uid, gid)


def _read_ini(path: str) -> dict[str, dict[str, str]]:
    secs: dict[str, dict[str, str]] = {}
    if not os.path.exists(path):
        return secs
    cur: str | None = None
    try:
        with open(path, "r", encoding="utf-8", errors="replace") as f:
            for line in f:
                s = line.strip()
                if not s or s.startswith("#") or s.startswith(";"):
                    continue
                if s.startswith("[") and s.endswith("]"):
                    cur = s[1:-1]
                    secs.setdefault(cur, {})
                elif cur is not None and "=" in line:
                    k, v = line.split("=", 1)
                    secs[cur][k.strip()] = v.strip()
    except OSError:
        return {}
    return secs


def update_ini(path: str, updates: dict[str, dict[str, str]], mode: int = 0o644) -> None:
    lines = []
    if os.path.exists(path):
        with open(path, "r", encoding="utf-8", errors="replace") as f:
            lines = f.read().splitlines()
    out = []
    cur_sec = None
    seen_secs = set()
    written_in_sec: dict[str, set[str]] = {s: set() for s in updates}

    def flush_missing(sec: str | None) -> None:
        if sec and sec in updates:
            for k, v in updates[sec].items():
                if k not in written_in_sec[sec]:
                    out.append(f"{k}={v}")
                    written_in_sec[sec].add(k)

    for line in lines:
        s = line.strip()
        if s.startswith("[") and s.endswith("]"):
            flush_missing(cur_sec)
            cur_sec = s[1:-1]
            seen_secs.add(cur_sec)
            out.append(line)
        elif cur_sec in updates and "=" in line and not s.startswith("#"):
            key = line.split("=", 1)[0].strip()
            if key in updates[cur_sec]:
                if key not in written_in_sec[cur_sec]:
                    out.append(f"{key}={updates[cur_sec][key]}")
                    written_in_sec[cur_sec].add(key)
            else:
                out.append(line)
        else:
            out.append(line)
    flush_missing(cur_sec)

    for sec, kvs in updates.items():
        if sec not in seen_secs:
            if out and out[-1] != "":
                out.append("")
            out.append(f"[{sec}]")
            for k, v in kvs.items():
                out.append(f"{k}={v}")

    _write_if_changed(path, "\n".join(out) + "\n", mode=mode)


# 1. kded5rc + kded6rc (KF6 kded6 reads kded5rc; keep both synced so bloat modules stay disabled)
kded_updates = {
    "Module-kscreen": {"autoload": "false" if backend == "x11-vnc" else "true"},
    "Module-kdeconnect": {"autoload": "false"},
    "Module-powerdevil": {"autoload": "false"},
    "Module-baloosearchmodule": {"autoload": "false"},
    "Module-browserintegrationflatpakintegrator": {"autoload": "false"},
    "Module-browserintegrationreminder": {"autoload": "false"},
    "Module-colorcorrectlocationupdater": {"autoload": "false"},
    "Module-desktopnotifier": {"autoload": "false"},
    "Module-device_automounter": {"autoload": "false"},
    "Module-donationmessage": {"autoload": "false"},
    "Module-filenamesearchmodule": {"autoload": "false"},
    "Module-freespacenotifier": {"autoload": "false"},
    "Module-geotimezoned": {"autoload": "false"},
    "Module-gtkconfig": {"autoload": "false"},
    "Module-kded_bolt": {"autoload": "false"},
    "Module-kded_plasma-welcome": {"autoload": "false"},
    "Module-kded_touchpad": {"autoload": "false"},
    "Module-kwrited": {"autoload": "false"},
    "Module-oom-notifier": {"autoload": "false"},
    "Module-plasmavault": {"autoload": "false"},
    "Module-remotenotifier": {"autoload": "false"},
    "Module-smart": {"autoload": "false"},
    "Module-smbwatcher": {"autoload": "false"},
    "Module-wpad-detector": {"autoload": "false"},
}
for _kded_rc in ("kded5rc", "kded6rc"):
    update_ini(os.path.join(cfg_dir, _kded_rc), kded_updates, mode=0o644)

# 1b. Disable Baloo indexing, bloat autostart apps, redundant portals, and D-Bus activated bloat
#     (KEEP udisksd & upowerd for USB drives & battery status!)
update_ini(
    os.path.join(cfg_dir, "baloofilerc"),
    {"Basic Settings": {"Indexing-Enabled": "false"}},
    mode=0o644,
)
autostart_dir = os.path.join(cfg_dir, "autostart")
ensure_droid_dir(autostart_dir, mode=0o755)
for _auto_disable in (
    "at-spi-dbus-bus.desktop",
    "baloo_file.desktop",
    "powerdevil.desktop",
    "kaccess.desktop",
    "org.kde.kdeconnect.daemon.desktop",
    "org.kde.discover.notifier.desktop",
    "org.kde.xwaylandvideobridge.desktop",
    "geoclue-demo-agent.desktop",
    "kup-daemon.desktop",
    "pulseaudio.desktop",
    "gmenudbusmenuproxy.desktop",
    "xembedsniproxy.desktop",
    "org.kde.plasma-fallback-session-restore.desktop",
):
    _write_if_changed(
        os.path.join(autostart_dir, _auto_disable),
        "[Desktop Entry]\nHidden=true\n",
        mode=0o644,
    )

# Avoid spawning duplicate xdg-desktop-portal-gtk alongside xdg-desktop-portal-kde
portal_cfg_dir = os.path.join(cfg_dir, "xdg-desktop-portal")
ensure_droid_dir(portal_cfg_dir, mode=0o755)
_write_if_changed(
    os.path.join(portal_cfg_dir, "kde-portals.conf"),
    "[preferred]\ndefault=kde\norg.freedesktop.impl.portal.Settings=kde\norg.freedesktop.impl.portal.Secret=kwallet\n",
    mode=0o644,
)

# Mask session D-Bus activation for bloat daemons (keeps dpkg files intact)
user_dbus_dir = "/home/droid/.local/share/dbus-1/services"
ensure_droid_dir("/home/droid/.local/share", mode=0o755)
ensure_droid_dir("/home/droid/.local/share/dbus-1", mode=0o755)
ensure_droid_dir(user_dbus_dir, mode=0o755)
for _svc_file, _svc_name in (
    ("org.kde.kdeconnect.service", "org.kde.kdeconnect"),
    ("org.bluez.obex.service", "org.bluez.obex"),
    ("org.a11y.Bus.service", "org.a11y.Bus"),
    ("org.freedesktop.impl.portal.desktop.gtk.service", "org.freedesktop.impl.portal.desktop.gtk"),
):
    _write_if_changed(
        os.path.join(user_dbus_dir, _svc_file),
        f"[D-BUS Service]\nName={_svc_name}\nExec=/bin/false\n",
        mode=0o644,
    )
# Plasma 6 plasmashell hard-requires kactivitymanagerd; ensure it is never masked
try:
    _kam_mask = os.path.join(user_dbus_dir, "org.kde.ActivityManager.service")
    if os.path.exists(_kam_mask):
        os.remove(_kam_mask)
except Exception:
    pass

# Mask system D-Bus activation for ModemManager on Wi-Fi-only tablet (keep UDisks2 & UPower!)
sys_dbus_dir = "/usr/local/share/dbus-1/system-services"
os.makedirs(sys_dbus_dir, mode=0o755, exist_ok=True)
_mm_path = os.path.join(sys_dbus_dir, "org.freedesktop.ModemManager1.service")
_mm_content = "[D-BUS Service]\nName=org.freedesktop.ModemManager1\nExec=/bin/false\nUser=root\n"
try:
    _mm_old = open(_mm_path, "r", encoding="utf-8", errors="replace").read() if os.path.exists(_mm_path) else None
    if _mm_old != _mm_content:
        with open(_mm_path, "w", encoding="utf-8") as _f:
            _f.write(_mm_content)
        os.chmod(_mm_path, 0o644)
        os.chown(_mm_path, 0, 0)
except OSError:
    pass

# Strip kdeconnect/vault/kupapplet from Plasma systemtray extraItems so plasmashell never activates them
appletsrc_path = os.path.join(cfg_dir, "plasma-org.kde.plasma.desktop-appletsrc")
if os.path.exists(appletsrc_path):
    try:
        with open(appletsrc_path, "r", encoding="utf-8", errors="replace") as _f:
            _ap_lines = _f.read().splitlines()
        _drop_plugins = {"org.kde.kdeconnect", "org.kde.plasma.vault", "org.kde.kupapplet"}
        _drop_prefixes = set()
        _cur_hdr = None
        for _ln in _ap_lines:
            _s = _ln.strip()
            if _s.startswith("[") and _s.endswith("]"):
                _cur_hdr = _s[1:-1]
            elif _cur_hdr and _s.startswith("plugin="):
                if _s.split("=", 1)[1].strip() in _drop_plugins and "[Applets][" in _cur_hdr:
                    _drop_prefixes.add(_cur_hdr)
        _new_lines = []
        _skip_sec = False
        _changed_ap = False
        for _ln in _ap_lines:
            _s = _ln.strip()
            if _s.startswith("[") and _s.endswith("]"):
                _sec = _s[1:-1]
                _skip_sec = any(_sec == _p or _sec.startswith(_p + "][") for _p in _drop_prefixes)
                if _skip_sec:
                    _changed_ap = True
                    continue
                _new_lines.append(_ln)
            elif _skip_sec:
                continue
            elif _s.startswith("extraItems="):
                _vals = [x for x in _s.split("=", 1)[1].split(",") if x and x not in _drop_plugins]
                _rebuilt = "extraItems=" + ",".join(_vals)
                if _rebuilt != _ln:
                    _changed_ap = True
                _new_lines.append(_rebuilt)
            else:
                _new_lines.append(_ln)
        if _changed_ap:
            _write_if_changed(appletsrc_path, "\n".join(_new_lines) + "\n", mode=0o600)
    except OSError:
        pass

# 2. kwinoutputconfig.json
kwin_out_path = os.path.join(cfg_dir, "kwinoutputconfig.json")
if not os.path.exists(kwin_out_path):
    _write_if_changed(
        kwin_out_path,
        json.dumps(
            [
                {
                    "data": [
                        {
                            "allowSdrSoftwareBrightness": False,
                            "autoRotation": "InTabletMode",
                            "brightness": 1,
                            "colorPowerTradeoff": "PreferEfficiency",
                            "colorProfileSource": "sRGB",
                            "connectorName": "SHENG-0",
                            "highDynamicRange": False,
                            "iccProfilePath": "",
                            "mode": {"height": 2032, "refreshRate": 144000, "width": 3048},
                            "overscan": 0,
                            "rgbRange": "Automatic",
                            "scale": 2,
                            "sdrBrightness": 200,
                            "sdrGamutWideness": 0,
                            "transform": "Normal",
                            "vrrPolicy": "Automatic",
                            "wideColorGamut": False,
                        }
                    ],
                    "name": "outputs",
                },
                {
                    "data": [
                        {
                            "lidClosed": False,
                            "outputs": [
                                {"enabled": True, "outputIndex": 0, "position": {"x": 0, "y": 0}, "priority": 0}
                            ],
                        }
                    ],
                    "name": "setups",
                },
            ],
            indent=4,
        )
        + "\n",
        mode=0o644,
    )
else:
    _ensure_droid_owner(kwin_out_path)
    try:
        with open(kwin_out_path, "r", encoding="utf-8", errors="replace") as f:
            kwin_cfg = json.load(f)
        if isinstance(kwin_cfg, list):
            kwin_changed = False
            for sec in kwin_cfg:
                if not isinstance(sec, dict) or sec.get("name") != "outputs":
                    continue
                data_list = sec.get("data")
                if not isinstance(data_list, list):
                    continue
                for out_entry in data_list:
                    if not isinstance(out_entry, dict) or out_entry.get("connectorName") != "SHENG-0":
                        continue
                    if out_entry.get("allowSdrSoftwareBrightness") is not False:
                        out_entry["allowSdrSoftwareBrightness"] = False
                        kwin_changed = True
                    if "brightness" in out_entry:
                        cur_b = out_entry.get("brightness")
                        if (
                            isinstance(cur_b, bool)
                            or not isinstance(cur_b, (int, float))
                            or not math.isfinite(float(cur_b))
                            or abs(float(cur_b) - 1.0) > 1e-6
                        ):
                            out_entry["brightness"] = 1
                            kwin_changed = True
            if kwin_changed:
                _write_if_changed(kwin_out_path, json.dumps(kwin_cfg, indent=4) + "\n", mode=0o644)
    except (OSError, ValueError):
        pass

# 2b. One-time migration to 200% (scale=2) on Wayland backend
scale_marker = os.path.join(cfg_dir, ".sheng_scale_200_v1")
if backend != "x11-vnc" and not os.path.exists(scale_marker):
    if os.path.exists(kwin_out_path):
        try:
            with open(kwin_out_path, "r", encoding="utf-8", errors="replace") as f:
                kwin_cfg = json.load(f)
            if isinstance(kwin_cfg, list):
                kwin_changed = False
                for sec in kwin_cfg:
                    if not isinstance(sec, dict) or sec.get("name") != "outputs":
                        continue
                    data_list = sec.get("data")
                    if not isinstance(data_list, list):
                        continue
                    for out_entry in data_list:
                        if not isinstance(out_entry, dict) or out_entry.get("connectorName") != "SHENG-0":
                            continue
                        cur_scale = out_entry.get("scale")
                        if (
                            isinstance(cur_scale, bool)
                            or not isinstance(cur_scale, (int, float))
                            or not math.isfinite(float(cur_scale))
                            or cur_scale <= 0
                            or abs(float(cur_scale) - 1.5) < 1e-6
                        ):
                            out_entry["scale"] = 2
                            kwin_changed = True
                if kwin_changed:
                    _write_if_changed(kwin_out_path, json.dumps(kwin_cfg, indent=4) + "\n", mode=0o644)
        except (OSError, ValueError):
            pass

    kcmfonts_path = os.path.join(cfg_dir, "kcmfonts")
    force_dpi = _read_ini(kcmfonts_path).get("General", {}).get("forceFontDPI")
    if force_dpi is not None and force_dpi != "0":
        update_ini(kcmfonts_path, {"General": {"forceFontDPI": "0"}}, mode=0o644)
    elif os.path.exists(kcmfonts_path):
        _ensure_droid_owner(kcmfonts_path)

    kdeglobals_path = os.path.join(cfg_dir, "kdeglobals")
    kscreen_sec = _read_ini(kdeglobals_path).get("KScreen", {})
    kscreen_updates: dict[str, str] = {}
    sf_val = kscreen_sec.get("ScaleFactor")
    if sf_val is not None:
        try:
            if abs(float(sf_val) - 1.5) < 1e-6:
                kscreen_updates["ScaleFactor"] = "2"
        except ValueError:
            pass
    ssf_val = kscreen_sec.get("ScreenScaleFactors")
    if ssf_val is not None:
        for part in ssf_val.split(";"):
            if "=" in part:
                _, sv = part.split("=", 1)
                try:
                    if abs(float(sv.strip()) - 1.5) < 1e-6:
                        kscreen_updates["ScreenScaleFactors"] = "SHENG-0=2;"
                        break
                except ValueError:
                    pass
    if kscreen_updates:
        update_ini(kdeglobals_path, {"KScreen": kscreen_updates}, mode=0o600)

    kscreen_dir = "/home/droid/.local/share/kscreen"
    if os.path.isdir(kscreen_dir):
        for root, _, files in os.walk(kscreen_dir):
            for fname in files:
                fpath = os.path.join(root, fname)
                try:
                    with open(fpath, "r", encoding="utf-8", errors="replace") as f:
                        if '"VNC-0"' in f.read(1048576):
                            os.remove(fpath)
                except OSError:
                    pass

    _write_if_changed(scale_marker, "", mode=0o644)

# 3. powerdevilrc (preserve Item 0 settings)
update_ini(
    os.path.join(cfg_dir, "powerdevilrc"),
    {
        "AC][Display": {
            "DimDisplayWhenIdle": "false",
            "TurnOffDisplayWhenIdle": "false",
            "UseProfileSpecificDisplayBrightness": "false",
        },
        "AC][SuspendAndShutdown": {"AutoSuspendAction": "0"},
        "Battery][Display": {
            "DimDisplayWhenIdle": "false",
            "TurnOffDisplayWhenIdle": "false",
            "UseProfileSpecificDisplayBrightness": "false",
        },
        "Battery][SuspendAndShutdown": {"AutoSuspendAction": "0"},
        "LowBattery][Display": {
            "DimDisplayWhenIdle": "false",
            "TurnOffDisplayWhenIdle": "false",
            "UseProfileSpecificDisplayBrightness": "false",
        },
        "LowBattery][SuspendAndShutdown": {"AutoSuspendAction": "0"},
    },
    mode=0o644,
)

# 4. UX 2: kwalletrc + Chromium/Chrome/VSCode flags
update_ini(
    os.path.join(cfg_dir, "kwalletrc"),
    {
        "Wallet": {
            "Enabled": "true",
            "First Use": "false",
            "Default Wallet": "kdewallet",
            "Close When Idle": "false",
            "Close on Screensaver": "false",
            "Prompt on Open": "false",
            "Launch Manager": "false",
        },
        "org.freedesktop.secrets": {"apiEnabled": "true"},
    },
    mode=0o600,
)
for flags_name in ("chromium-flags.conf", "chrome-flags.conf", "code-flags.conf"):
    fp = os.path.join(cfg_dir, flags_name)
    cur_lines = []
    if os.path.exists(fp):
        with open(fp, "r", encoding="utf-8", errors="replace") as f:
            cur_lines = f.read().splitlines()
    has_store = any(line.strip().startswith("--password-store=") for line in cur_lines)
    if not has_store:
        cur_lines.append("--password-store=kwallet6")
    _write_if_changed(fp, "\n".join(cur_lines) + "\n", mode=0o644)

# 5. Bug 5 & UX 3: kwinrc + kdeglobals + kglobalshortcutsrc
update_ini(
    os.path.join(cfg_dir, "kwinrc"),
    {
        "Compositing": {
            "AnimationSpeed": "1",
            "Backend": "OpenGL",
            "Enabled": "true",
            "WindowsBlockCompositing": "false",
        },
        "Plugins": {
            "blurEnabled": "false",
            "contrastEnabled": "false",
            "translucencyEnabled": "false",
            "kwin4_effect_fadeEnabled": "false",
            "kwin4_effect_scaleEnabled": "false",
            "slidingpopupsEnabled": "false",
            "overviewEnabled": "true",
            "windowviewEnabled": "true",
            "showdesktopEnabled": "true",
        },
        "ModifierOnlyShortcuts": {
            "Meta": "org.kde.plasmashell,/PlasmaShell,org.kde.PlasmaShell,activateLauncherMenu",
        },
    },
    mode=0o644,
)
update_ini(
    os.path.join(cfg_dir, "kdeglobals"),
    {"KDE": {"AnimationDurationFactor": "0.25"}},
    mode=0o600,
)

# Repair kglobalshortcutsrc preserving default/description columns (fields 1 and 2)
kgs_path = os.path.join(cfg_dir, "kglobalshortcutsrc")
shortcut_targets = {
    "kwin": {
        "Walk Through Windows": ("Alt+Tab", "Alt+Tab", "Walk Through Windows"),
        "Walk Through Windows (Reverse)": ("Alt+Shift+Tab", "Alt+Shift+Tab", "Walk Through Windows (Reverse)"),
        "Show Desktop": ("Meta+D", "Meta+D", "Peek at Desktop"),
        "Overview": ("Meta+W\\tMeta+Tab", "Meta+W", "Toggle Overview"),
        "Expose": ("Ctrl+F9", "Ctrl+F9", "Toggle Present Windows (Current desktop)"),
        "ExposeAll": ("Ctrl+F10\\tLaunch (C)", "Ctrl+F10\\tLaunch (C)", "Toggle Present Windows (All desktops)"),
        "Grid View": ("Meta+G", "Meta+G", "Toggle Grid View"),
        "Window Close": ("Alt+F4", "Alt+F4", "Close Window"),
        "Switch to Desktop 1": ("Ctrl+F1", "Ctrl+F1", "Switch to Desktop 1"),
        "Switch to Desktop 2": ("Ctrl+F2", "Ctrl+F2", "Switch to Desktop 2"),
        "Switch to Desktop 3": ("Ctrl+F3", "Ctrl+F3", "Switch to Desktop 3"),
        "Switch to Desktop 4": ("Ctrl+F4", "Ctrl+F4", "Switch to Desktop 4"),
    },
    "plasmashell": {
        "activate application launcher": ("Meta\\tAlt+F1", "Meta\\tAlt+F1", "Activate Application Launcher"),
    },
}
kgs_lines = []
if os.path.exists(kgs_path):
    with open(kgs_path, "r", encoding="utf-8", errors="replace") as f:
        kgs_lines = f.read().splitlines()

kgs_out = []
cur_sec = None
seen_secs = set()
written_keys = {s: set() for s in shortcut_targets}

def flush_kgs(sec: str | None) -> None:
    if sec and sec in shortcut_targets:
        for k, (act, dflt, desc) in shortcut_targets[sec].items():
            if k not in written_keys[sec]:
                kgs_out.append(f"{k}={act},{dflt},{desc}")
                written_keys[sec].add(k)

for line in kgs_lines:
    s = line.strip()
    if s.startswith("[") and s.endswith("]"):
        flush_kgs(cur_sec)
        cur_sec = s[1:-1]
        seen_secs.add(cur_sec)
        kgs_out.append(line)
    elif cur_sec in shortcut_targets and "=" in line and not s.startswith("#"):
        k, val = line.split("=", 1)
        k_s = k.strip()
        if k_s in shortcut_targets[cur_sec]:
            if k_s not in written_keys[cur_sec]:
                act, dflt, desc = shortcut_targets[cur_sec][k_s]
                parts = val.split(",", 2)
                if len(parts) == 3:
                    kgs_out.append(f"{k_s}={act},{parts[1]},{parts[2]}")
                elif len(parts) == 2:
                    kgs_out.append(f"{k_s}={act},{parts[1]},{desc}")
                else:
                    kgs_out.append(f"{k_s}={act},{dflt},{desc}")
                written_keys[cur_sec].add(k_s)
        else:
            kgs_out.append(line)
    else:
        kgs_out.append(line)
flush_kgs(cur_sec)

for sec, items in shortcut_targets.items():
    if sec not in seen_secs:
        if kgs_out and kgs_out[-1] != "":
            kgs_out.append("")
        kgs_out.append(f"[{sec}]")
        for k, (act, dflt, desc) in items.items():
            kgs_out.append(f"{k}={act},{dflt},{desc}")

_write_if_changed(kgs_path, "\n".join(kgs_out) + "\n", mode=0o600)

# 6. Kitty font-size zoom persistence
kitty_dir = os.path.join(cfg_dir, "kitty")
ensure_droid_dir(kitty_dir, mode=0o755)
kitty_conf_path = os.path.join(kitty_dir, "kitty.conf")
kitty_saved_font_path = os.path.join(kitty_dir, "saved-font-size.conf")
if not os.path.exists(kitty_saved_font_path):
    _write_if_changed(kitty_saved_font_path, "", mode=0o644)
else:
    _ensure_droid_owner(kitty_saved_font_path)

if os.path.exists(kitty_conf_path):
    try:
        with open(kitty_conf_path, "r", encoding="utf-8", errors="replace") as f:
            kitty_conf = f.read()
    except OSError:
        kitty_conf = ""
else:
    kitty_conf = "shell /usr/bin/zsh\nfont_size 12.0\n"

kitty_persist_block = (
    "# BEGIN SHENG_KITTY_PERSIST\n"
    "map ctrl+equal change_font_size all +1.0\n"
    "map ctrl+plus change_font_size all +1.0\n"
    "map ctrl+kp_add change_font_size all +1.0\n"
    "map ctrl+minus change_font_size all -1.0\n"
    "map ctrl+kp_subtract change_font_size all -1.0\n"
    "map ctrl+0 change_font_size all 12.0\n"
    "watcher /usr/local/share/sheng/kitty_zoom_persist.py\n"
    "globinclude saved-font-size.conf\n"
    "# END SHENG_KITTY_PERSIST\n"
)
if "# BEGIN SHENG_KITTY_PERSIST" not in kitty_conf:
    if kitty_conf and not kitty_conf.endswith("\n"):
        kitty_conf += "\n"
    if kitty_conf and not kitty_conf.endswith("\n\n"):
        kitty_conf += "\n"
    kitty_conf += kitty_persist_block
    _write_if_changed(kitty_conf_path, kitty_conf, mode=0o644)
else:
    _ensure_droid_owner(kitty_conf_path)

# 7. Konsole writable default profile (preserve user font/zoom edits)
konsole_dir = "/home/droid/.local/share/konsole"
ensure_droid_dir(konsole_dir, mode=0o755)
sheng_profile_path = os.path.join(konsole_dir, "Sheng.profile")
if not os.path.exists(sheng_profile_path):
    _write_if_changed(
        sheng_profile_path,
        "[Appearance]\nFont=Monospace,12,-1,5,400,0,0,0,0,0,0,0,0,0,0,1\n\n[General]\nName=Sheng\n",
        mode=0o644,
    )
else:
    _ensure_droid_owner(sheng_profile_path)

konsolerc_path = os.path.join(cfg_dir, "konsolerc")
if not _read_ini(konsolerc_path).get("Desktop Entry", {}).get("DefaultProfile"):
    update_ini(konsolerc_path, {"Desktop Entry": {"DefaultProfile": "Sheng.profile"}}, mode=0o644)
else:
    _ensure_droid_owner(konsolerc_path)
PY_CFG_EOF

    if [ "$SHENG_DESKTOP_BACKEND" = "x11-vnc" ]; then
        write_if_changed /etc/profile.d/sheng-desktop.sh 0644 <<'PROFILE_X11_EOF'
umask 0002
export LANG="zh_CN.UTF-8"
export XDG_SESSION_TYPE="x11"
export DISPLAY=":1"
unset WAYLAND_DISPLAY LIBGL_ALWAYS_SOFTWARE ENABLE_SHENG_DRM_LAYER
export VK_ICD_FILENAMES="/usr/share/vulkan/icd.d/freedreno_icd.json"
export MESA_LOADER_DRIVER_OVERRIDE="zink"
export GALLIUM_DRIVER="zink"
export LIBGL_KOPPER_DRI2="1"
export QT_QPA_PLATFORM="xcb"
export GDK_BACKEND="x11"
export GTK_IM_MODULE="fcitx"
export QT_IM_MODULE="fcitx"
export XMODIFIERS="@im=fcitx"
export SDL_IM_MODULE="fcitx"
export PULSE_SERVER="unix:/tmp/pulse-socket"
export XDG_RUNTIME_DIR="/tmp/xdg-runtime-droid"
if [ -r /tmp/xdg-runtime-droid/dbus-session.env ]; then
    . /tmp/xdg-runtime-droid/dbus-session.env
else
    export DBUS_SESSION_BUS_ADDRESS="unix:path=/tmp/xdg-runtime-droid/bus"
fi
PROFILE_X11_EOF
    else
        write_if_changed /etc/profile.d/sheng-desktop.sh 0644 <<'PROFILE_WL_EOF'
umask 0002
unset LIBGL_ALWAYS_SOFTWARE LIBGL_KOPPER_DRI2 PULSE_SERVER GALLIUM_DRIVER
export LANG="zh_CN.UTF-8"
export XDG_SESSION_TYPE="wayland"
export WAYLAND_DISPLAY="wayland-0"
export DISPLAY=":0"
export ENABLE_SHENG_DRM_LAYER="1"
export VK_ICD_FILENAMES="/usr/share/vulkan/icd.d/freedreno_icd.json"
export MESA_LOADER_DRIVER_OVERRIDE="zink"
export MESA_SHADER_CACHE_MAX_SIZE="${MESA_SHADER_CACHE_MAX_SIZE:-2G}"
export NO_AT_BRIDGE="1"
export QT_LINUX_ACCESSIBILITY_ALWAYS_ON="0"
export PLASMA_PRELOAD_POLICY="0"
if [ -r /usr/local/lib/libShengDrmSyncFix.so ]; then
    case ":${LD_PRELOAD:-}:" in
        *:/usr/local/lib/libShengDrmSyncFix.so:*) ;;
        *) export LD_PRELOAD="/usr/local/lib/libShengDrmSyncFix.so${LD_PRELOAD:+:${LD_PRELOAD}}" ;;
    esac
fi
export QT_QPA_PLATFORM="wayland"
export GDK_BACKEND="wayland,x11"
export GTK_IM_MODULE="fcitx"
export QT_IM_MODULE="fcitx"
export XMODIFIERS="@im=fcitx"
export SDL_IM_MODULE="fcitx"
export XDG_RUNTIME_DIR="/tmp/xdg-runtime-droid"
if [ -r /tmp/xdg-runtime-droid/dbus-session.env ]; then
    . /tmp/xdg-runtime-droid/dbus-session.env
else
    export DBUS_SESSION_BUS_ADDRESS="unix:path=/tmp/xdg-runtime-droid/bus"
fi
if [ -r /usr/local/share/sheng/gpu_env.sh ]; then
    . /usr/local/share/sheng/gpu_env.sh
elif [ -r /data/adb/sheng_boot/gpu_env.sh ]; then
    . /data/adb/sheng_boot/gpu_env.sh
fi
PROFILE_WL_EOF
    fi

    write_if_changed /etc/profile.d/sheng-session.sh 0644 <<'SHENG_SESSION_ENV_EOF'
export XDG_RUNTIME_DIR="${XDG_RUNTIME_DIR:-/tmp/xdg-runtime-droid}"
if [ -r /tmp/xdg-runtime-droid/dbus-session.env ]; then
    . /tmp/xdg-runtime-droid/dbus-session.env
else
    export DBUS_SESSION_BUS_ADDRESS="${DBUS_SESSION_BUS_ADDRESS:-unix:path=/tmp/xdg-runtime-droid/bus}"
fi
_backend="${SHENG_DESKTOP_BACKEND:-}"
if [ -z "$_backend" ] && [ -r /etc/sheng-desktop-backend ]; then
    _backend=$(tr -d ' \t\r\n' </etc/sheng-desktop-backend 2>/dev/null || true)
fi
if [ "$_backend" = "x11-vnc" ]; then
    export XDG_SESSION_TYPE="x11"
    export DISPLAY="${DISPLAY:-:1}"
else
    export XDG_SESSION_TYPE="wayland"
    export WAYLAND_DISPLAY="${WAYLAND_DISPLAY:-wayland-0}"
    export DISPLAY="${DISPLAY:-:0}"
fi
unset _backend
SHENG_SESSION_ENV_EOF

    if [ -d /home/droid ]; then
        if [ ! -f /home/droid/.bashrc ] || ! grep -q '# >>> sheng-session >>>' /home/droid/.bashrc 2>/dev/null; then
            cat <<'BASHRC_SNIPPET_EOF' >> /home/droid/.bashrc

# >>> sheng-session >>>
if [ -r /etc/profile.d/sheng-session.sh ]; then
    . /etc/profile.d/sheng-session.sh
fi
# <<< sheng-session <<<
BASHRC_SNIPPET_EOF
        fi
        chown 1000:100 /home/droid/.bashrc 2>/dev/null || true
    fi

    mkdir -p /etc/polkit-1/rules.d
    chown 0:988 /etc/polkit-1/rules.d 2>/dev/null || true
    chmod 0750 /etc/polkit-1/rules.d 2>/dev/null || true
    if [ -f /etc/polkit-1/rules.d/50-sheng-droid.rules ]; then
        chown 0:988 /etc/polkit-1/rules.d/50-sheng-droid.rules 2>/dev/null || true
        chmod 0644 /etc/polkit-1/rules.d/50-sheng-droid.rules 2>/dev/null || true
    fi
}

start_ttyd_only() {
    set_sheng_core_ctl 0
    if [ -d /etc/ttyd ] && [ -x /usr/local/bin/ttyd ] && ! pgrep -x ttyd >/dev/null 2>&1; then
        nohup sh -c '[ -w /sys/fs/cgroup/cgroup.procs ] && echo $$ > /sys/fs/cgroup/cgroup.procs 2>/dev/null || true; echo $$ > /tmp/sheng-ttyd.pid 2>/dev/null || true; exec /usr/local/bin/ttyd -S -C /etc/ttyd/server.crt -K /etc/ttyd/server.key -p 7681 -i 127.0.0.1 -W /bin/bash -l' </dev/null >/tmp/ttyd.log 2>&1 &
    fi
}

ensure_system_services() {
    _reload_dbus="${1:-1}"
    _dbus_started=0
    if [ ! -S /run/dbus/system_bus_socket ] || ! pgrep -f "dbus-daemon --system" >/dev/null 2>&1; then
        rm -f /run/dbus/pid /run/dbus/system_bus_socket
        dbus-daemon --system --fork </dev/null >/tmp/dbus-system.log 2>&1 || true
        _dbus_started=1
    fi
    if [ "$_reload_dbus" = "1" ] || [ "$_dbus_started" = "1" ]; then
        dbus-send --system --type=method_call --dest=org.freedesktop.DBus /org/freedesktop/DBus org.freedesktop.DBus.ReloadConfig >/dev/null 2>&1 || true
    fi

    if [ -x /usr/local/bin/sheng-dbus-bridge ] && ! pgrep -f "/usr/local/bin/sheng-dbus-bridge" >/dev/null 2>&1; then
        nohup env -i \
            PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin \
            HOME=/root LANG=zh_CN.UTF-8 TMPDIR=/tmp \
            DBUS_SYSTEM_BUS_ADDRESS=unix:path=/run/dbus/system_bus_socket \
            /usr/local/bin/sheng-dbus-bridge </dev/null >/tmp/sheng-dbus-bridge.log 2>&1 &
        _i=0
        while [ "$_i" -lt 30 ]; do
            _dbus_names=$(dbus-send --system --dest=org.freedesktop.DBus --print-reply /org/freedesktop/DBus org.freedesktop.DBus.ListNames 2>/dev/null || true)
            if printf '%s\n' "$_dbus_names" | grep -q '"org.freedesktop.NetworkManager"' && \
               printf '%s\n' "$_dbus_names" | grep -q '"org.bluez"'; then
                break
            fi
            _i=$((_i + 1))
            sleep 0.1
        done
    fi

    start_ttyd_only
}

warm_open_kwallet() {
    [ -S /tmp/xdg-runtime-droid/bus ] || return 0
    setpriv --reuid=1000 --regid=100 --init-groups env -i \
        PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin \
        HOME=/home/droid USER=droid LOGNAME=droid LANG=zh_CN.UTF-8 \
        TMPDIR=/tmp XDG_RUNTIME_DIR=/tmp/xdg-runtime-droid \
        DBUS_SESSION_BUS_ADDRESS=unix:path=/tmp/xdg-runtime-droid/bus \
        python3 - <<'PY_WALLET_EOF' >/tmp/sheng-kwallet-init.log 2>&1 || true
import hashlib
import os
import subprocess
import time
from gi.repository import Gio, GLib

bus_addr = os.environ["DBUS_SESSION_BUS_ADDRESS"]
kdir = "/home/droid/.local/share/kwalletd"
salt_path = os.path.join(kdir, "kdewallet.salt")
kwl_path = os.path.join(kdir, "kdewallet.kwl")
os.makedirs(kdir, mode=0o700, exist_ok=True)


def connect_bus():
    return Gio.DBusConnection.new_for_address_sync(
        bus_addr,
        Gio.DBusConnectionFlags.AUTHENTICATION_CLIENT | Gio.DBusConnectionFlags.MESSAGE_BUS_CONNECTION,
        None,
        None,
    )


def ensure_kwalletd(bus):
    def has_owner():
        res = bus.call_sync(
            "org.freedesktop.DBus",
            "/org/freedesktop/DBus",
            "org.freedesktop.DBus",
            "NameHasOwner",
            GLib.Variant("(s)", ("org.kde.kwalletd6",)),
            GLib.VariantType("(b)"),
            Gio.DBusCallFlags.NONE,
            2000,
            None,
        )
        return bool(res.unpack()[0])

    if has_owner():
        return
    subprocess.Popen(
        ["/usr/bin/kwalletd6"],
        stdin=subprocess.DEVNULL,
        stdout=open("/tmp/kwalletd6.log", "ab"),
        stderr=subprocess.STDOUT,
        close_fds=True,
    )
    for _ in range(40):
        if has_owner():
            return
        time.sleep(0.1)


def read_or_create_salt(force_new: bool = False) -> bytes:
    if not force_new and os.path.isfile(salt_path) and os.path.getsize(salt_path) == 56:
        with open(salt_path, "rb") as f:
            data = f.read()
        if len(data) == 56:
            return data
    salt = os.urandom(56)
    with open(salt_path, "wb") as f:
        f.write(salt)
    os.chmod(salt_path, 0o600)
    return salt


def try_pam_open(bus, key_hash: bytes) -> bool:
    try:
        bus.call_sync(
            "org.kde.kwalletd6",
            "/modules/kwalletd6",
            "org.kde.KWallet",
            "pamOpen",
            GLib.Variant("(sayi)", ("kdewallet", key_hash, 0)),
            None,
            Gio.DBusCallFlags.NONE,
            5000,
            None,
        )
        r = bus.call_sync(
            "org.kde.kwalletd6",
            "/modules/kwalletd6",
            "org.kde.KWallet",
            "isOpen",
            GLib.Variant("(s)", ("kdewallet",)),
            GLib.VariantType("(b)"),
            Gio.DBusCallFlags.NONE,
            3000,
            None,
        )
        return bool(r.unpack()[0])
    except Exception as exc:
        print("pamOpen attempt failed:", exc)
        return False


bus = connect_bus()
ensure_kwalletd(bus)
salt = read_or_create_salt(force_new=False)
key_hash = hashlib.pbkdf2_hmac("sha512", b"", salt, 50000, dklen=56)

if not try_pam_open(bus, key_hash):
    if os.path.exists(kwl_path):
        bak = kwl_path + ".bak"
        try:
            os.replace(kwl_path, bak)
        except OSError:
            pass
    subprocess.run(["pkill", "-u", "1000", "-x", "kwalletd6"], check=False)
    time.sleep(0.2)
    salt = read_or_create_salt(force_new=True)
    key_hash = hashlib.pbkdf2_hmac("sha512", b"", salt, 50000, dklen=56)
    ensure_kwalletd(bus)
    try_pam_open(bus, key_hash)

subprocess.run(
    ["/usr/bin/qdbus6", "org.kde.kwalletd6", "/modules/kwalletd6", "org.kde.KWallet.open", "kdewallet", "0", "sheng-warm"],
    check=False,
)


def unlock_secret_service(bus) -> None:
    svc = "org.freedesktop.secrets"
    root = "/org/freedesktop/secrets"
    iface = "org.freedesktop.Secret.Service"
    try:
        bus.call_sync(
            svc,
            root,
            iface,
            "OpenSession",
            GLib.Variant("(sv)", ("plain", GLib.Variant("s", ""))),
            GLib.VariantType("(vo)"),
            Gio.DBusCallFlags.NONE,
            5000,
            None,
        )
        cols = ["/org/freedesktop/secrets/collection/kdewallet"]
        try:
            default_col = bus.call_sync(
                svc,
                root,
                iface,
                "ReadAlias",
                GLib.Variant("(s)", ("default",)),
                GLib.VariantType("(o)"),
                Gio.DBusCallFlags.NONE,
                3000,
                None,
            ).unpack()[0]
            if default_col and default_col != "/" and default_col not in cols:
                cols.append(default_col)
        except Exception:
            pass
        _, prompt = bus.call_sync(
            svc,
            root,
            iface,
            "Unlock",
            GLib.Variant("(ao)", (cols,)),
            GLib.VariantType("(aoo)"),
            Gio.DBusCallFlags.NONE,
            5000,
            None,
        ).unpack()
        if prompt and prompt != "/":
            bus.call_sync(
                svc,
                prompt,
                "org.freedesktop.Secret.Prompt",
                "Prompt",
                GLib.Variant("(s)", ("",)),
                None,
                Gio.DBusCallFlags.NONE,
                5000,
                None,
            )
        for _ in range(25):
            all_unlocked = True
            for col_path in cols:
                try:
                    locked = bus.call_sync(
                        svc,
                        col_path,
                        "org.freedesktop.DBus.Properties",
                        "Get",
                        GLib.Variant("(ss)", ("org.freedesktop.Secret.Collection", "Locked")),
                        GLib.VariantType("(v)"),
                        Gio.DBusCallFlags.NONE,
                        3000,
                        None,
                    ).unpack()[0]
                    if bool(locked):
                        all_unlocked = False
                        break
                except Exception:
                    continue
            if all_unlocked:
                return
            time.sleep(0.1)
    except Exception as exc:
        print("secret service unlock warning:", exc)


unlock_secret_service(bus)
PY_WALLET_EOF
}

ensure_wayland_runtime_deps() {
    ensure_gui_cgroup
    mkdir -p /home/droid/.config/pulse
    chown 1000:100 /home/droid/.config/pulse
    if [ -f /home/droid/.config/pulse/client.conf ] && grep -q '/tmp/pulse-socket' /home/droid/.config/pulse/client.conf 2>/dev/null; then
        [ -f /home/droid/.config/pulse/client.conf.x11-vnc ] || cp /home/droid/.config/pulse/client.conf /home/droid/.config/pulse/client.conf.x11-vnc
        chown 1000:100 /home/droid/.config/pulse/client.conf.x11-vnc 2>/dev/null || true
    fi
    printf 'autospawn = no\n' > /home/droid/.config/pulse/client.conf
    chown 1000:100 /home/droid/.config/pulse/client.conf

    if [ -x /usr/local/bin/sheng-input-mux ] && ! pgrep -f "/usr/local/bin/sheng-input-mux" >/dev/null 2>&1; then
        rm -f /run/sheng-hwc/input.sock
        nohup sh -c '
            [ -w /sys/fs/cgroup/sheng_linux_gui/cgroup.procs ] && echo $$ > /sys/fs/cgroup/sheng_linux_gui/cgroup.procs 2>/dev/null || true
            exec env -i \
                PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin \
                HOME=/root LANG=zh_CN.UTF-8 TMPDIR=/tmp \
                /usr/local/bin/sheng-input-mux --sock /run/sheng-hwc/input.sock
        ' </dev/null >/tmp/sheng-input-mux.log 2>&1 &
        _i=0
        while [ "$_i" -lt 30 ]; do
            [ -S /run/sheng-hwc/input.sock ] && break
            _i=$((_i + 1))
            sleep 0.1
        done
    fi
    [ -S /run/sheng-hwc/input.sock ] && chmod 0666 /run/sheng-hwc/input.sock 2>/dev/null || true

    if [ ! -S /tmp/xdg-runtime-droid/bus ] || ! pgrep -u droid -f "dbus-daemon --session" >/dev/null 2>&1; then
        rm -f /tmp/xdg-runtime-droid/bus
        nohup sh -c '
            [ -w /sys/fs/cgroup/sheng_linux_gui/cgroup.procs ] && echo $$ > /sys/fs/cgroup/sheng_linux_gui/cgroup.procs 2>/dev/null || true
            exec setpriv --reuid=1000 --regid=100 --init-groups env -i \
                PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin \
                HOME=/home/droid USER=droid LOGNAME=droid LANG=zh_CN.UTF-8 \
                TMPDIR=/tmp XDG_RUNTIME_DIR=/tmp/xdg-runtime-droid \
                dbus-daemon --session --address="unix:path=/tmp/xdg-runtime-droid/bus" --nofork --nopidfile
        ' </dev/null >/tmp/dbus-session.log 2>&1 &
        _i=0
        while [ "$_i" -lt 30 ]; do
            [ -S /tmp/xdg-runtime-droid/bus ] && break
            _i=$((_i + 1))
            sleep 0.1
        done
    fi
    printf "export DBUS_SESSION_BUS_ADDRESS='unix:path=/tmp/xdg-runtime-droid/bus'\n" > /tmp/xdg-runtime-droid/dbus-session.env
    chown 1000:100 /tmp/xdg-runtime-droid/dbus-session.env

    if ! pgrep -u droid -x pipewire >/dev/null 2>&1; then
        rm -f /tmp/xdg-runtime-droid/pipewire-0 /tmp/xdg-runtime-droid/pipewire-0.lock
        nohup sh -c '
            [ -w /sys/fs/cgroup/sheng_linux_gui/cgroup.procs ] && echo $$ > /sys/fs/cgroup/sheng_linux_gui/cgroup.procs 2>/dev/null || true
            exec setpriv --reuid=1000 --regid=100 --init-groups env -i \
                PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin \
                HOME=/home/droid USER=droid LOGNAME=droid LANG=zh_CN.UTF-8 \
                TMPDIR=/tmp XDG_RUNTIME_DIR=/tmp/xdg-runtime-droid \
                DBUS_SESSION_BUS_ADDRESS=unix:path=/tmp/xdg-runtime-droid/bus \
                pipewire
        ' </dev/null >/tmp/pipewire.log 2>&1 &
        _i=0
        while [ "$_i" -lt 30 ]; do
            [ -S /tmp/xdg-runtime-droid/pipewire-0 ] && break
            _i=$((_i + 1))
            sleep 0.1
        done
    fi

    if ! pgrep -u droid -x wireplumber >/dev/null 2>&1; then
        nohup sh -c '
            [ -w /sys/fs/cgroup/sheng_linux_gui/cgroup.procs ] && echo $$ > /sys/fs/cgroup/sheng_linux_gui/cgroup.procs 2>/dev/null || true
            exec setpriv --reuid=1000 --regid=100 --init-groups env -i \
                PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin \
                HOME=/home/droid USER=droid LOGNAME=droid LANG=zh_CN.UTF-8 \
                TMPDIR=/tmp XDG_RUNTIME_DIR=/tmp/xdg-runtime-droid \
                DBUS_SESSION_BUS_ADDRESS=unix:path=/tmp/xdg-runtime-droid/bus \
                wireplumber
        ' </dev/null >/tmp/wireplumber.log 2>&1 &
        sleep 0.3
    fi

    if ! pgrep -u droid -x pipewire-pulse >/dev/null 2>&1; then
        rm -f /tmp/xdg-runtime-droid/pulse/native /tmp/xdg-runtime-droid/pulse/pid
        nohup sh -c '
            [ -w /sys/fs/cgroup/sheng_linux_gui/cgroup.procs ] && echo $$ > /sys/fs/cgroup/sheng_linux_gui/cgroup.procs 2>/dev/null || true
            exec setpriv --reuid=1000 --regid=100 --init-groups env -i \
                PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin \
                HOME=/home/droid USER=droid LOGNAME=droid LANG=zh_CN.UTF-8 \
                TMPDIR=/tmp XDG_RUNTIME_DIR=/tmp/xdg-runtime-droid \
                DBUS_SESSION_BUS_ADDRESS=unix:path=/tmp/xdg-runtime-droid/bus \
                pipewire-pulse
        ' </dev/null >/tmp/pipewire-pulse.log 2>&1 &
        _i=0
        while [ "$_i" -lt 30 ]; do
            [ -S /tmp/xdg-runtime-droid/pulse/native ] && break
            _i=$((_i + 1))
            sleep 0.1
        done
    fi

    _pw_bridge_started=0
    if [ -x /usr/local/bin/sheng-pw-bridge ] && ! pgrep -u droid -f "/usr/local/bin/sheng-pw-bridge" >/dev/null 2>&1; then
        rm -f /run/sheng-hwc/audio.sock
        nohup sh -c '
            [ -w /sys/fs/cgroup/sheng_linux_gui/cgroup.procs ] && echo $$ > /sys/fs/cgroup/sheng_linux_gui/cgroup.procs 2>/dev/null || true
            exec setpriv --reuid=1000 --regid=100 --init-groups env -i \
                PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin \
                HOME=/home/droid USER=droid LOGNAME=droid LANG=zh_CN.UTF-8 \
                TMPDIR=/tmp XDG_RUNTIME_DIR=/tmp/xdg-runtime-droid \
                DBUS_SESSION_BUS_ADDRESS=unix:path=/tmp/xdg-runtime-droid/bus \
                /usr/local/bin/sheng-pw-bridge --sock /run/sheng-hwc/audio.sock
        ' </dev/null >/tmp/sheng-pw-bridge.log 2>&1 &
        _pw_bridge_started=1
        _i=0
        while [ "$_i" -lt 30 ]; do
            [ -S /run/sheng-hwc/audio.sock ] && break
            _i=$((_i + 1))
            sleep 0.1
        done
    fi
    [ -S /run/sheng-hwc/audio.sock ] && chmod 0666 /run/sheng-hwc/audio.sock 2>/dev/null || true

    if [ "$_pw_bridge_started" -eq 1 ]; then
        _i=0
        while [ "$_i" -lt 20 ]; do
            if setpriv --reuid=1000 --regid=100 --init-groups env -i \
                PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin \
                HOME=/home/droid USER=droid LOGNAME=droid \
                XDG_RUNTIME_DIR=/tmp/xdg-runtime-droid \
                DBUS_SESSION_BUS_ADDRESS=unix:path=/tmp/xdg-runtime-droid/bus \
                pactl list short sinks 2>/dev/null | grep -q "sheng_android_aaudio"; then
                break
            fi
            _i=$((_i + 1))
            sleep 0.1
        done
    fi
}

write_kwin_wrapper() {
    # Wayland-native fcitx5 wrapper (disables xcb/xim addons & unsets DISPLAY so fcitx5 doesn't wake lazy Xwayland at boot)
    write_if_changed /usr/local/bin/sheng-fcitx5 0755 <<'FCITX_WRAP_EOF'
#!/bin/sh
exec env -u DISPLAY /usr/bin/fcitx5 --disable=xcb,xim "$@"
FCITX_WRAP_EOF
    # Skip legacy X11 ksmserver in Wayland mode (saves ~91MB RSS and keeps Xwayland lazy on-demand)
    write_if_changed /usr/local/bin/ksmserver 0755 <<'KSMSERVER_SHIM_EOF'
#!/bin/sh
exit 0
KSMSERVER_SHIM_EOF
    # Avoid waking lazy Xwayland at Plasma login just for kcminit/krdb X11 resource sync
    write_if_changed /usr/local/bin/xrdb 0755 <<'XRDB_SHIM_EOF'
#!/bin/sh
if [ "${SHENG_DESKTOP_BACKEND:-wayland-hwc}" != "x11-vnc" ] && ! pgrep -u droid -x Xwayland >/dev/null 2>&1; then
    exit 0
fi
exec /usr/bin/xrdb "$@"
XRDB_SHIM_EOF
    write_if_changed /usr/local/bin/kcminit_startup 0755 <<'KCMINIT_SHIM_EOF'
#!/bin/sh
if [ "${SHENG_DESKTOP_BACKEND:-wayland-hwc}" != "x11-vnc" ]; then
    exec env -u DISPLAY /usr/bin/kcminit_startup "$@"
fi
exec /usr/bin/kcminit_startup "$@"
KCMINIT_SHIM_EOF
    write_if_changed /usr/local/bin/kwin_wayland 0755 <<'KWIN_WRAP_EOF'
#!/bin/sh
if [ "$SHENG_DESKTOP_BACKEND" = "x11-vnc" ]; then
    exec /usr/bin/kwin_wayland "$@"
fi
exec env QSG_RHI_BACKEND=opengl /usr/local/bin/kwin_wayland_sheng \
    --no-lockscreen \
    --width 3048 --height 2032 --refresh 144000 \
    --inputmethod /usr/local/bin/sheng-fcitx5 \
    "$@" >>/tmp/kwin-wayland.log 2>&1
KWIN_WRAP_EOF
}

reset_kwin_showing_desktop() {
    [ -S /tmp/xdg-runtime-droid/bus ] || return 0
    command -v dbus-send >/dev/null 2>&1 || return 0
    _sd_state=$(timeout 2 setpriv --reuid=1000 --regid=100 --init-groups env -i \
        PATH=/usr/bin:/bin XDG_RUNTIME_DIR=/tmp/xdg-runtime-droid \
        DBUS_SESSION_BUS_ADDRESS=unix:path=/tmp/xdg-runtime-droid/bus \
        dbus-send --session --dest=org.kde.KWin --type=method_call \
        --print-reply=literal --reply-timeout=1500 \
        /KWin org.freedesktop.DBus.Properties.Get \
        string:org.kde.KWin string:showingDesktop 2>/dev/null || true)
    case "$_sd_state" in
        *true*)
            timeout 2 setpriv --reuid=1000 --regid=100 --init-groups env -i \
                PATH=/usr/bin:/bin XDG_RUNTIME_DIR=/tmp/xdg-runtime-droid \
                DBUS_SESSION_BUS_ADDRESS=unix:path=/tmp/xdg-runtime-droid/bus \
                dbus-send --session --dest=org.kde.KWin --type=method_call \
                --print-reply=literal --reply-timeout=1500 \
                /KWin org.kde.KWin.showDesktop boolean:false >/dev/null 2>&1 || true
            ;;
    esac
}

ping_session_dbus_service() {
    _svc="$1"
    _path="$2"
    [ -S /tmp/xdg-runtime-droid/bus ] || return 0
    command -v dbus-send >/dev/null 2>&1 || return 0
    timeout 3 setpriv --reuid=1000 --regid=100 --init-groups env -i \
        PATH=/usr/bin:/bin XDG_RUNTIME_DIR=/tmp/xdg-runtime-droid \
        DBUS_SESSION_BUS_ADDRESS=unix:path=/tmp/xdg-runtime-droid/bus \
        dbus-send --session --dest="$_svc" --type=method_call \
        --print-reply=literal --reply-timeout=2500 \
        "$_path" org.freedesktop.DBus.Peer.Ping >/dev/null 2>&1
}

launch_plasmashell_only() {
    ensure_gui_cgroup
    reset_kwin_showing_desktop
    rm -f /tmp/xdg-runtime-droid/kwin_wayland* 2>/dev/null || true
    [ -s /tmp/plasma-session.log ] && cp -f /tmp/plasma-session.log /tmp/plasma-session.prev.log 2>/dev/null || true
    : > /tmp/plasma-session.log
    chown 1000:100 /tmp/plasma-session.log
    chmod 0664 /tmp/plasma-session.log
    _sheng_preload=""
    [ -r /usr/local/lib/libShengDrmSyncFix.so ] && _sheng_preload="/usr/local/lib/libShengDrmSyncFix.so"
    _sheng_xauth=$(ls -t /tmp/xdg-runtime-droid/xauth_* 2>/dev/null | head -n 1 || true)
    nohup sh -c '
        [ -w /sys/fs/cgroup/sheng_linux_gui/cgroup.procs ] && echo $$ > /sys/fs/cgroup/sheng_linux_gui/cgroup.procs 2>/dev/null || true
        exec setpriv --reuid=1000 --regid=100 --init-groups env -i \
            PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin \
            HOME=/home/droid USER=droid LOGNAME=droid LANG=zh_CN.UTF-8 \
            TMPDIR=/tmp XDG_RUNTIME_DIR=/tmp/xdg-runtime-droid \
            DBUS_SESSION_BUS_ADDRESS=unix:path=/tmp/xdg-runtime-droid/bus \
            XDG_SESSION_TYPE=wayland WAYLAND_DISPLAY=wayland-0 DISPLAY=:0 \
            ${2:+XAUTHORITY="$2"} \
            XDG_CURRENT_DESKTOP=KDE DESKTOP_SESSION=plasma \
            ENABLE_SHENG_DRM_LAYER=1 \
            VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/freedreno_icd.json \
            MESA_LOADER_DRIVER_OVERRIDE=zink \
            MESA_SHADER_CACHE_MAX_SIZE=2G \
            NO_AT_BRIDGE=1 \
            QT_LINUX_ACCESSIBILITY_ALWAYS_ON=0 \
            PLASMA_PRELOAD_POLICY=none \
            ${1:+LD_PRELOAD="$1"} \
            QT_QPA_PLATFORM=wayland \
            XMODIFIERS=@im=fcitx \
            sh -c "[ -r /usr/local/share/sheng/gpu_env.sh ] && . /usr/local/share/sheng/gpu_env.sh; [ -r /data/adb/sheng_boot/gpu_env.sh ] && . /data/adb/sheng_boot/gpu_env.sh; exec /usr/bin/plasmashell"
    ' sh "$_sheng_preload" "$_sheng_xauth" </dev/null >/tmp/plasma-session.log 2>&1 &
}

launch_wayland_session() {
    ensure_gui_cgroup
    pkill -u droid -f "/usr/bin/startplasma-wayland" >/dev/null 2>&1 || true
    pkill -u droid -x plasma_session >/dev/null 2>&1 || true
    pkill -u droid -f "kwin_wayland_wrapper" >/dev/null 2>&1 || true
    pkill -u droid -f "/usr/local/bin/kwin_wayland_sheng" >/dev/null 2>&1 || true
    pkill -u droid -x plasmashell >/dev/null 2>&1 || true
    pkill -u droid -x fcitx5 >/dev/null 2>&1 || true
    sleep 0.2
    rm -f /run/sheng-hwc/display.sock /tmp/xdg-runtime-droid/wayland-* /tmp/.X11-unix/X0 /tmp/.X0-lock
    : > /tmp/kwin-wayland.log
    chown 1000:100 /tmp/kwin-wayland.log
    : > /tmp/plasma-session.log
    chown 1000:100 /tmp/plasma-session.log
    chmod 0664 /tmp/plasma-session.log
    _sheng_preload=""
    [ -r /usr/local/lib/libShengDrmSyncFix.so ] && _sheng_preload="/usr/local/lib/libShengDrmSyncFix.so"
    nohup sh -c '
        [ -w /sys/fs/cgroup/sheng_linux_gui/cgroup.procs ] && echo $$ > /sys/fs/cgroup/sheng_linux_gui/cgroup.procs 2>/dev/null || true
        exec setpriv --reuid=1000 --regid=100 --init-groups env -i \
            PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin \
            HOME=/home/droid USER=droid LOGNAME=droid LANG=zh_CN.UTF-8 \
            TMPDIR=/tmp XDG_RUNTIME_DIR=/tmp/xdg-runtime-droid \
            DBUS_SESSION_BUS_ADDRESS=unix:path=/tmp/xdg-runtime-droid/bus \
            XDG_SESSION_TYPE=wayland XDG_CURRENT_DESKTOP=KDE DESKTOP_SESSION=plasma \
            ENABLE_SHENG_DRM_LAYER=1 \
            VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/freedreno_icd.json \
            MESA_LOADER_DRIVER_OVERRIDE=zink \
            MESA_SHADER_CACHE_MAX_SIZE=2G \
            NO_AT_BRIDGE=1 \
            QT_LINUX_ACCESSIBILITY_ALWAYS_ON=0 \
            PLASMA_PRELOAD_POLICY=none \
            ${1:+LD_PRELOAD="$1"} \
            QT_QPA_PLATFORM=wayland \
            XMODIFIERS=@im=fcitx \
            SHENG_DESKTOP_BACKEND=wayland-hwc \
            sh -c "[ -r /usr/local/share/sheng/gpu_env.sh ] && . /usr/local/share/sheng/gpu_env.sh; [ -r /data/adb/sheng_boot/gpu_env.sh ] && . /data/adb/sheng_boot/gpu_env.sh; exec /usr/bin/startplasma-wayland"
    ' sh "$_sheng_preload" </dev/null >/tmp/plasma-session.log 2>&1 &
    _i=0
    while [ "$_i" -lt 100 ]; do
        [ -S /run/sheng-hwc/display.sock ] && [ -S /tmp/xdg-runtime-droid/wayland-0 ] && break
        _i=$((_i + 1))
        sleep 0.1
    done
    chmod 0666 /run/sheng-hwc/display.sock /run/sheng-hwc/input.sock /run/sheng-hwc/audio.sock 2>/dev/null || true
}

stop_supervisor() {
    if [ -r "$SUP_PID_FILE" ]; then
        _spid=$(cat "$SUP_PID_FILE" 2>/dev/null || true)
        if [ -n "$_spid" ] && kill -0 "$_spid" 2>/dev/null; then
            kill -TERM "$_spid" >/dev/null 2>&1 || true
            _w=0
            while [ "$_w" -lt 15 ] && kill -0 "$_spid" 2>/dev/null; do
                _w=$((_w + 1))
                sleep 0.1
            done
            kill -KILL "$_spid" >/dev/null 2>&1 || true
        fi
        rm -f "$SUP_PID_FILE"
    fi
    pkill -f "/usr/local/bin/start-sheng-gui.sh --supervisor" >/dev/null 2>&1 || true
}

stop_desktop_only() {
    ensure_gui_cgroup
    touch "$STOP_FLAG"
    stop_supervisor

    pkill -u droid -f "/usr/bin/startplasma-wayland" >/dev/null 2>&1 || true
    pkill -u droid -x plasma_session >/dev/null 2>&1 || true
    pkill -u droid -f "kwin_wayland_wrapper" >/dev/null 2>&1 || true
    pkill -u droid -f "/usr/local/bin/kwin_wayland_sheng" >/dev/null 2>&1 || true
    pkill -u droid -x startplasma-x11 >/dev/null 2>&1 || true
    pkill -u droid -x kwin_x11 >/dev/null 2>&1 || true
    pkill -u droid -x plasmashell >/dev/null 2>&1 || true
    pkill -u droid -x Xwayland >/dev/null 2>&1 || true
    pkill -u droid -x fcitx5 >/dev/null 2>&1 || true
    pkill -u droid -x kwalletd6 >/dev/null 2>&1 || true
    pkill -u droid -x kded6 >/dev/null 2>&1 || true
    pkill -u droid -x ksmserver >/dev/null 2>&1 || true
    pkill -u droid -x org_kde_powerdevil >/dev/null 2>&1 || true
    pkill -u droid -x kaccess >/dev/null 2>&1 || true
    pkill -u droid -x kdeconnectd >/dev/null 2>&1 || true
    pkill -u droid -x kactivitymanagerd >/dev/null 2>&1 || true
    pkill -u droid -x gmenudbusmenuproxy >/dev/null 2>&1 || true
    pkill -u droid -x xembedsniproxy >/dev/null 2>&1 || true
    pkill -u droid -x xsettingsd >/dev/null 2>&1 || true
    pkill -u droid -x obexd >/dev/null 2>&1 || true
    pkill -u droid -f "xdg-desktop-portal" >/dev/null 2>&1 || true
    pkill -u droid -f "xdg-permission-store" >/dev/null 2>&1 || true
    pkill -u droid -f "at-spi" >/dev/null 2>&1 || true
    pkill -u droid -x dconf-service >/dev/null 2>&1 || true
    pkill -u droid -f "/usr/local/bin/sheng-pw-bridge" >/dev/null 2>&1 || true
    pkill -u droid -x pipewire-pulse >/dev/null 2>&1 || true
    pkill -u droid -x wireplumber >/dev/null 2>&1 || true
    pkill -u droid -x pipewire >/dev/null 2>&1 || true
    pkill -u droid -x pulseaudio >/dev/null 2>&1 || true
    pkill -x Xtigervnc >/dev/null 2>&1 || true
    pkill -f "/usr/local/bin/sheng-input-mux" >/dev/null 2>&1 || true
    pkill -u droid -f "dbus-daemon --session" >/dev/null 2>&1 || true
    sleep 0.5
    pkill -KILL -u droid -f "/usr/local/bin/kwin_wayland_sheng" >/dev/null 2>&1 || true
    pkill -KILL -u droid -x plasmashell >/dev/null 2>&1 || true
    rm -f /run/sheng-hwc/display.sock /run/sheng-hwc/input.sock /run/sheng-hwc/audio.sock \
          /tmp/xdg-runtime-droid/wayland-* /tmp/xdg-runtime-droid/bus \
          /tmp/.X11-unix/X0 /tmp/.X0-lock /tmp/.X1-lock /tmp/.X11-unix/X1 /tmp/pulse-socket
}

stop_desktop_session() {
    stop_desktop_only
    pkill -f "/usr/local/bin/sheng-dbus-bridge" >/dev/null 2>&1 || true
    pkill -x ttyd >/dev/null 2>&1 || true
    pkill -x upowerd >/dev/null 2>&1 || true
    pkill -x udisksd >/dev/null 2>&1 || true
    pkill -x ModemManager >/dev/null 2>&1 || true
    pkill -x polkitd >/dev/null 2>&1 || true
    pkill -f "dbus-daemon --system" >/dev/null 2>&1 || true
    sleep 0.4
    pkill -KILL -f "/usr/local/bin/sheng-dbus-bridge" >/dev/null 2>&1 || true
    pkill -KILL -f "dbus-daemon --system" >/dev/null 2>&1 || true
    pkill -KILL -x ttyd >/dev/null 2>&1 || true
    rm -f /run/dbus/pid /run/dbus/system_bus_socket /tmp/sheng-ttyd.pid 2>/dev/null || true
    set_sheng_core_ctl 1
    sync 2>/dev/null || true
}

start_desktop_session() {
    set_sheng_core_ctl 0
    rm -f "$STOP_FLAG"
    unset DISPLAY WAYLAND_DISPLAY LIBGL_ALWAYS_SOFTWARE PULSE_SERVER
    init_common_dirs_and_configs
    install_desktop_tools
    ensure_system_services

    if [ "$SHENG_DESKTOP_BACKEND" = "x11-vnc" ]; then
        pkill -f "/usr/local/bin/kwin_wayland_sheng" >/dev/null 2>&1 || true
        pkill -f "/usr/local/bin/sheng-input-mux" >/dev/null 2>&1 || true
        pkill -f "/usr/local/bin/sheng-pw-bridge" >/dev/null 2>&1 || true
        pkill -u droid -x pipewire-pulse >/dev/null 2>&1 || true
        pkill -u droid -x wireplumber >/dev/null 2>&1 || true
        pkill -u droid -x pipewire >/dev/null 2>&1 || true
        pkill -u droid -f "/usr/bin/startplasma-wayland" >/dev/null 2>&1 || true
        pkill -u droid -x plasma_session >/dev/null 2>&1 || true
        pkill -u droid -f "kwin_wayland_wrapper" >/dev/null 2>&1 || true
        pkill -u droid -x plasmashell >/dev/null 2>&1 || true
        pkill -u droid -x fcitx5 >/dev/null 2>&1 || true
        rm -f /run/sheng-hwc/display.sock /run/sheng-hwc/input.sock /run/sheng-hwc/audio.sock /usr/local/bin/kwin_wayland /usr/local/bin/ksmserver /usr/local/bin/xrdb /usr/local/bin/kcminit_startup /usr/local/bin/sheng-fcitx5

        mkdir -p /home/droid/.config/pulse
        chown 1000:100 /home/droid/.config/pulse
        if [ -f /home/droid/.config/pulse/client.conf.x11-vnc ]; then
            cp /home/droid/.config/pulse/client.conf.x11-vnc /home/droid/.config/pulse/client.conf
        else
            printf 'autospawn = no\ndefault-server = unix:/tmp/pulse-socket\n' > /home/droid/.config/pulse/client.conf
        fi
        chown 1000:100 /home/droid/.config/pulse/client.conf

        export DISPLAY=":1"
        unset WAYLAND_DISPLAY LIBGL_ALWAYS_SOFTWARE
        export PULSE_SERVER="unix:/tmp/pulse-socket"

        if ! pgrep -x Xtigervnc >/dev/null 2>&1; then
            rm -f /tmp/.X1-lock /tmp/.X11-unix/X1
            nohup setpriv --reuid=1000 --regid=100 --init-groups env -i \
                PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin \
                HOME=/home/droid USER=droid LOGNAME=droid LANG=zh_CN.UTF-8 \
                TMPDIR=/tmp XDG_RUNTIME_DIR=/tmp/xdg-runtime-droid \
                Xtigervnc :1 -rfbport 5900 -geometry 2286x1524 -depth 24 -dpi 144 \
                -SecurityTypes None -localhost yes -AlwaysShared \
                -AcceptSetDesktopSize=1 -AcceptCutText=1 -SendCutText=1 \
                -dpms -s 0 -ac -nolisten tcp \
                </dev/null >/tmp/xtigervnc.log 2>&1 &
            _i=0
            while [ "$_i" -lt 30 ]; do
                if grep -q ":170C " /proc/net/tcp /proc/net/tcp6 2>/dev/null && DISPLAY=:1 xdpyinfo >/dev/null 2>&1; then
                    break
                fi
                _i=$((_i + 1))
                sleep 0.2
            done
        fi

        if ! pgrep -u droid -x pulseaudio >/dev/null 2>&1; then
            rm -f /tmp/pulse-socket
            setpriv --reuid=1000 --regid=100 --init-groups env -i \
                PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin \
                HOME=/home/droid USER=droid LOGNAME=droid LANG=zh_CN.UTF-8 \
                TMPDIR=/tmp XDG_RUNTIME_DIR=/tmp/xdg-runtime-droid \
                pulseaudio --daemonize=yes --exit-idle-time=-1 -n \
                -F /home/droid/.config/pulse/default.pa \
                --log-target=file:/tmp/pulseaudio.log \
                </dev/null >/tmp/pulseaudio-start.log 2>&1 || true
        fi

        if ! pgrep -u droid -x plasmashell >/dev/null 2>&1 && ! pgrep -u droid -x startplasma-x11 >/dev/null 2>&1; then
            nohup setpriv --reuid=1000 --regid=100 --init-groups env -i \
                PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin \
                HOME=/home/droid USER=droid LOGNAME=droid LANG=zh_CN.UTF-8 \
                TMPDIR=/tmp DISPLAY=:1 XDG_RUNTIME_DIR=/tmp/xdg-runtime-droid \
                XDG_SESSION_TYPE=x11 XDG_CURRENT_DESKTOP=KDE DESKTOP_SESSION=plasma \
                VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/freedreno_icd.json \
                MESA_LOADER_DRIVER_OVERRIDE=zink GALLIUM_DRIVER=zink LIBGL_KOPPER_DRI2=1 \
                QT_QPA_PLATFORM=xcb GDK_BACKEND=x11 \
                GTK_IM_MODULE=fcitx QT_IM_MODULE=fcitx XMODIFIERS=@im=fcitx SDL_IM_MODULE=fcitx \
                PULSE_SERVER=unix:/tmp/pulse-socket \
                DBUS_SESSION_BUS_ADDRESS=unix:path=/tmp/xdg-runtime-droid/bus \
                /bin/bash -c "umask 0002; fcitx5 -d -r >/tmp/fcitx5.log 2>&1; exec startplasma-x11" \
                </dev/null >/tmp/plasma-session.log 2>&1 &
        fi
    else
        if pgrep -x Xtigervnc >/dev/null 2>&1 || pgrep -u droid -x pulseaudio >/dev/null 2>&1 || pgrep -u droid -x startplasma-x11 >/dev/null 2>&1; then
            pkill -x Xtigervnc >/dev/null 2>&1 || true
            pkill -u droid -x pulseaudio >/dev/null 2>&1 || true
            pkill -u droid -x startplasma-x11 >/dev/null 2>&1 || true
            pkill -u droid -x kwin_x11 >/dev/null 2>&1 || true
            pkill -u droid -x plasmashell >/dev/null 2>&1 || true
            rm -f /tmp/.X1-lock /tmp/.X11-unix/X1 /tmp/pulse-socket
        fi

        ensure_wayland_runtime_deps
        write_kwin_wrapper

        if [ -x /usr/local/bin/kwin_wayland_sheng ] && ! pgrep -u droid -f "/usr/local/bin/kwin_wayland_sheng" >/dev/null 2>&1; then
            launch_wayland_session
        fi
        chmod 0666 /run/sheng-hwc/display.sock /run/sheng-hwc/input.sock /run/sheng-hwc/audio.sock 2>/dev/null || true

        # Wait briefly for plasmashell on initial boot/restart and warm-open kdewallet
        _w=0
        while [ "$_w" -lt 40 ] && ! pgrep -u droid -x plasmashell >/dev/null 2>&1; do
            _w=$((_w + 1))
            sleep 0.2
        done
        warm_open_kwallet

        if ! pgrep -f "/usr/local/bin/start-sheng-gui.sh --supervisor" >/dev/null 2>&1; then
            nohup /usr/local/bin/start-sheng-gui.sh --supervisor </dev/null >>/tmp/sheng-desktop-supervisor.log 2>&1 &
        fi
    fi
}

run_supervisor() {
    [ "$SHENG_DESKTOP_BACKEND" = "x11-vnc" ] && exit 0
    if [ -r "$SUP_PID_FILE" ]; then
        _old=$(cat "$SUP_PID_FILE" 2>/dev/null || true)
        if [ -n "$_old" ] && [ "$_old" != "$$" ] && kill -0 "$_old" 2>/dev/null; then
            exit 0
        fi
    fi
    echo "$$" > "$SUP_PID_FILE"
    trap 'rm -f "$SUP_PID_FILE"; exit 0' INT TERM HUP

    _fail_streak=0
    _kw_pid=""
    _pl_pid=""
    _pl_seen_pid=""
    while [ ! -f "$STOP_FLAG" ]; do
        if is_gui_cgroup_frozen; then
            sleep 30
            continue
        fi

        _kw_alive=0
        if [ -n "$_kw_pid" ] && kill -0 "$_kw_pid" 2>/dev/null && [ -S /run/sheng-hwc/display.sock ]; then
            _kw_alive=1
        else
            _kw_pid=$(pgrep -u droid -f "/usr/local/bin/kwin_wayland_sheng" 2>/dev/null | head -n 1 || true)
            if [ -n "$_kw_pid" ] && [ -S /run/sheng-hwc/display.sock ]; then
                _kw_alive=1
            fi
        fi

        if [ "$_kw_alive" -eq 0 ] && [ -x /usr/local/bin/kwin_wayland_sheng ]; then
            sleep 1
            [ -f "$STOP_FLAG" ] && break
            is_gui_cgroup_frozen && { sleep 15; continue; }
            _kw_pid=$(pgrep -u droid -f "/usr/local/bin/kwin_wayland_sheng" 2>/dev/null | head -n 1 || true)
            if [ -z "$_kw_pid" ] || [ ! -S /run/sheng-hwc/display.sock ]; then
                printf '%s supervisor: kwin_wayland_sheng down, relaunching Wayland session\n' "$(date '+%F %T' 2>/dev/null || true)"
                ensure_system_services 0
                ensure_wayland_runtime_deps
                launch_wayland_session
                _w=0
                while [ "$_w" -lt 30 ] && ! pgrep -u droid -x plasmashell >/dev/null 2>&1; do
                    _w=$((_w + 1))
                    sleep 0.2
                done
                warm_open_kwallet
                _kw_pid=$(pgrep -u droid -f "/usr/local/bin/kwin_wayland_sheng" 2>/dev/null | head -n 1 || true)
                _pl_pid=$(pgrep -u droid -x plasmashell 2>/dev/null | head -n 1 || true)
                _pl_seen_pid=""
                _fail_streak=$((_fail_streak + 1))
                [ "$_fail_streak" -gt 4 ] && sleep 10
                continue
            fi
        fi

        _pl_alive=0
        if [ -n "$_pl_pid" ] && kill -0 "$_pl_pid" 2>/dev/null; then
            _pl_alive=1
        else
            _pl_pid=$(pgrep -u droid -x plasmashell 2>/dev/null | head -n 1 || true)
            [ -n "$_pl_pid" ] && _pl_alive=1
        fi

        if [ "$_kw_alive" -eq 1 ] && [ -S /tmp/xdg-runtime-droid/wayland-0 ]; then
            if [ "$_pl_alive" -eq 0 ]; then
                sleep 2
                [ -f "$STOP_FLAG" ] && break
                is_gui_cgroup_frozen && { sleep 15; continue; }
                _pl_pid=$(pgrep -u droid -x plasmashell 2>/dev/null | head -n 1 || true)
                if [ -z "$_pl_pid" ] && [ -n "$_kw_pid" ] && kill -0 "$_kw_pid" 2>/dev/null; then
                    printf '%s supervisor: plasmashell down, respawning\n' "$(date '+%F %T' 2>/dev/null || true)"
                    launch_plasmashell_only
                    _pl_seen_pid=""
                    _fail_streak=$((_fail_streak + 1))
                    [ "$_fail_streak" -gt 4 ] && sleep 10
                    continue
                fi
            else
                if [ "$_pl_pid" = "$_pl_seen_pid" ] && [ -S /tmp/xdg-runtime-droid/bus ]; then
                    if ! ping_session_dbus_service org.kde.plasmashell /PlasmaShell; then
                        if ! is_gui_cgroup_frozen && [ ! -f "$STOP_FLAG" ]; then
                            sleep 5
                            [ -f "$STOP_FLAG" ] && break
                            is_gui_cgroup_frozen && { sleep 15; continue; }
                            _pl_cur=$(pgrep -u droid -x plasmashell 2>/dev/null | head -n 1 || true)
                            if [ -n "$_pl_cur" ] && [ "$_pl_cur" = "$_pl_pid" ] && \
                               kill -0 "$_kw_pid" 2>/dev/null && \
                               ! ping_session_dbus_service org.kde.plasmashell /PlasmaShell && \
                               ! is_gui_cgroup_frozen && \
                               ping_session_dbus_service org.kde.KWin /KWin; then
                                printf '%s supervisor: plasmashell pid=%s unresponsive on DBus, killing and respawning\n' "$(date '+%F %T' 2>/dev/null || true)" "$_pl_pid"
                                kill -TERM "$_pl_pid" >/dev/null 2>&1 || true
                                sleep 1
                                kill -0 "$_pl_pid" 2>/dev/null && kill -KILL "$_pl_pid" >/dev/null 2>&1 || true
                                sleep 0.3
                                launch_plasmashell_only
                                _pl_pid=""
                                _pl_seen_pid=""
                                _fail_streak=$((_fail_streak + 1))
                                [ "$_fail_streak" -gt 4 ] && sleep 10
                                continue
                            fi
                        fi
                    fi
                else
                    _pl_seen_pid="$_pl_pid"
                fi
                _fail_streak=0
            fi
        fi
        sleep 30
    done
    rm -f "$SUP_PID_FILE"
}

print_status() {
    _kw=$(pgrep -u droid -f "/usr/local/bin/kwin_wayland_sheng" 2>/dev/null | head -n 1 || true)
    _pl=$(pgrep -u droid -x plasmashell 2>/dev/null | head -n 1 || true)
    _fc=$(pgrep -u droid -x fcitx5 2>/dev/null | head -n 1 || true)
    _sb=$(pgrep -u droid -f "dbus-daemon --session" 2>/dev/null | head -n 1 || true)
    _pw=$(pgrep -u droid -x pipewire 2>/dev/null | head -n 1 || true)
    _db=$(pgrep -f "/usr/local/bin/sheng-dbus-bridge" 2>/dev/null | head -n 1 || true)
    _im=$(pgrep -f "/usr/local/bin/sheng-input-mux" 2>/dev/null | head -n 1 || true)
    _sup=$(pgrep -f "/usr/local/bin/start-sheng-gui.sh --supervisor" 2>/dev/null | head -n 1 || true)
    _tt=$(pgrep -x ttyd 2>/dev/null | head -n 1 || true)
    _run=0
    [ -n "$_kw" ] && [ -n "$_pl" ] && [ -S /run/sheng-hwc/display.sock ] && _run=1
    _stopped=0
    [ -f "$STOP_FLAG" ] && _stopped=1
    _frozen=0
    is_gui_cgroup_frozen && _frozen=1
    if [ "$JSON_OUT" -eq 1 ]; then
        printf '{"running":%s,"stopped":%s,"ttyd_running":%s,"frozen":%s,"backend":"%s","kwin_pid":%s,"plasmashell_pid":%s,"fcitx5_pid":%s,"session_dbus_pid":%s,"pipewire_pid":%s,"dbus_bridge_pid":%s,"input_mux_pid":%s,"supervisor_pid":%s,"ttyd_pid":%s,"display_sock":%s,"input_sock":%s,"session_bus":%s}\n' \
            "$([ "$_run" -eq 1 ] && echo true || echo false)" \
            "$([ "$_stopped" -eq 1 ] && echo true || echo false)" \
            "$([ -n "$_tt" ] && echo true || echo false)" \
            "$([ "$_frozen" -eq 1 ] && echo true || echo false)" \
            "$SHENG_DESKTOP_BACKEND" \
            "${_kw:-0}" "${_pl:-0}" "${_fc:-0}" "${_sb:-0}" "${_pw:-0}" "${_db:-0}" "${_im:-0}" "${_sup:-0}" "${_tt:-0}" \
            "$([ -S /run/sheng-hwc/display.sock ] && echo true || echo false)" \
            "$([ -S /run/sheng-hwc/input.sock ] && echo true || echo false)" \
            "$([ -S /tmp/xdg-runtime-droid/bus ] && echo true || echo false)"
        return 0
    else
        echo "backend=$SHENG_DESKTOP_BACKEND running=$_run stopped=$_stopped frozen=$_frozen kwin=$_kw plasma=$_pl fcitx5=$_fc dbus_session=$_sb pipewire=$_pw dbus_bridge=$_db input_mux=$_im supervisor=$_sup ttyd=$_tt"
    fi
    [ "$_run" -eq 1 ]
}

case "$ACTION" in
    start)
        start_desktop_session
        ;;
    start-ttyd)
        init_common_dirs_and_configs
        start_ttyd_only
        ;;
    restart)
        stop_desktop_only
        start_desktop_session
        ;;
    stop|stop-inner)
        stop_desktop_session
        ;;
    restart-plasma)
        set_sheng_core_ctl 0
        ensure_gui_cgroup
        init_common_dirs_and_configs
        pkill -u droid -x plasmashell >/dev/null 2>&1 || true
        sleep 0.5
        pkill -KILL -u droid -x plasmashell >/dev/null 2>&1 || true
        sleep 0.2
        if [ -S /tmp/xdg-runtime-droid/wayland-0 ] && pgrep -u droid -f "/usr/local/bin/kwin_wayland_sheng" >/dev/null 2>&1; then
            launch_plasmashell_only
            _w=0
            while [ "$_w" -lt 40 ] && ! pgrep -u droid -x plasmashell >/dev/null 2>&1; do
                _w=$((_w + 1))
                sleep 0.2
            done
        else
            start_desktop_session
        fi
        ;;
    supervisor)
        run_supervisor
        ;;
    status)
        print_status
        ;;
esac
SHENG_GUI_EOF
    chmod 0755 /data/adb/sheng_boot/start-sheng-gui.sh
    chown 0:0 /data/adb/sheng_boot/start-sheng-gui.sh
    chcon u:object_r:system_file:s0 /data/adb/sheng_boot/start-sheng-gui.sh 2>/dev/null || true

    # Issue 1/2: Magisk post-fs-data script to apply SurfaceFlinger duration/cache/latch props before SF starts
    mkdir -p /data/adb/post-fs-data.d
    cat <<'SHENG_SF_EOF' > /data/adb/post-fs-data.d/10-sheng-sf-props.sh
#!/system/bin/sh
# Apply SurfaceFlinger SM8550 video-mode LCD (3048x2032, 144/120/90/60/30Hz) tuning before surfaceflinger starts
RP=/data/adb/magisk/magisk
[ -x "$RP" ] || RP=/debug_ramdisk/magisk
[ -x "$RP" ] || RP=""
apply_prop() {
    if [ -n "$RP" ]; then
        "$RP" resetprop -n "$1" "$2" 2>/dev/null || true
    elif command -v resetprop >/dev/null 2>&1; then
        resetprop -n "$1" "$2" 2>/dev/null || true
    else
        setprop "$1" "$2" 2>/dev/null || true
    fi
}
# Pipelined SM8550 durations: sf.duration > vsyncPeriod at 144Hz (6.94ms) & 120Hz (8.33ms) avoids Video-Mode
# presentFence HWC backpressure, while app.duration=13.67ms covers 3048x2032 GPU time & enables 3-acquired queue at 144Hz
apply_prop debug.sf.use_phase_offsets_as_durations 1
apply_prop debug.sf.late.app.duration 13666666
apply_prop debug.sf.late.sf.duration 10500000
apply_prop debug.sf.early.app.duration 13666666
apply_prop debug.sf.early.sf.duration 10500000
apply_prop debug.sf.earlyGl.app.duration 13666666
apply_prop debug.sf.earlyGl.sf.duration 12000000
# 90Hz (11.11ms) override so SF wakes before V_{k-1} instead of 0.61ms after it
apply_prop debug.sf.late.sf.duration.90 12000000
apply_prop debug.sf.early.sf.duration.90 12000000
apply_prop debug.sf.earlyGl.sf.duration.90 13500000
# Android 16 reads auto_latch_unsignaled (stock vendor had 0 + dead latch_unsignaled=1); enable AutoSingleLayer
apply_prop debug.sf.auto_latch_unsignaled 1
# Keep client composition cache enabled (lower GPU overhead), match SDM HWC sync contract, avoid GPU-comp backpressure stutter
apply_prop debug.sf.disable_client_composition_cache 0
apply_prop debug.sf.predict_hwc_composition_strategy 0
apply_prop debug.sf.enable_gl_backpressure 0
# Keep 60fps fixed content off 144Hz, and prevent premature touch-up downclock mid-fling while keeping 1100ms idle->30Hz
apply_prop debug.sf.frame_rate_multiple_threshold 144
apply_prop ro.surface_flinger.set_touch_timer_ms 500
SHENG_SF_EOF
    chmod 0755 /data/adb/post-fs-data.d/10-sheng-sf-props.sh
    chown 0:0 /data/adb/post-fs-data.d/10-sheng-sf-props.sh
    chcon u:object_r:system_file:s0 /data/adb/post-fs-data.d/10-sheng-sf-props.sh 2>/dev/null || true

    # External USB-C DP/HDMI dock-agnostic boot baseline: safe uncompressed first-connect
    # (dsc=0, fec=0, ssc=0) with full SM8550 hardware ceiling (widebus=1, max_pclk_khz=675000,
    # max_lclk_khz=810000, max_bw_code=30) so 4-lane direct 4K60/2K144 cables are never capped,
    # while sheng-dp-guard.sh dynamically negotiates per-dock DPCD/OUI quirks and bandwidth.
    cat <<'SHENG_DP_EOF' > /data/adb/post-fs-data.d/11-sheng-dp-fix.sh
#!/system/bin/sh
# Xiaomi Pad 6S Pro 12.4 (sheng, SM8550-AB) dock-agnostic boot DP baseline.
# - Safe universal first-connect posture: dsc=0, fec=0, ssc=0 (prevents ~200ms resets on
#   branch bridge docks like Xiaomi 2717:50bb before sheng-dp-guard probes DPCD; direct native
#   DP displays & opt-in trial-dsc docks are promoted dynamically by sheng-dp-guard.sh).
# - Full SM8550 hardware ceiling at boot: widebus_mode=1, max_pclk_khz=675000, max_lclk_khz=810000,
#   max_bw_code=30 (NEVER hardcode 2-lane 270000kHz against 4-lane direct 4K60/2K144 cables;
#   sheng-dp-guard computes exact min(675000, rate*lanes/6) per connected dock).
# - Keeps max_bw_code=30 always (msm_drm falls back to RBR 1-lane if max_bw_code < sink DPCD).
# - Raises connect_notification_delay_ms from 150ms to 500ms for Type-C PD/UCSI + PS5169 settle.
# - Uses a transient private debugfs mount and always leaves debugfs_mounts=0.

DBG_MNT="/dev/.dp_dbg_$$"
cleanup_dbg() {
    umount "$DBG_MNT" 2>/dev/null || true
    rmdir "$DBG_MNT" 2>/dev/null || true
}
trap cleanup_dbg EXIT INT TERM

if mkdir -p "$DBG_MNT" 2>/dev/null; then
    if mount -t debugfs none "$DBG_MNT" 2>/dev/null; then
        [ -w "$DBG_MNT/drm_dp/dsc_feature_enable" ] && echo 0 > "$DBG_MNT/drm_dp/dsc_feature_enable" 2>/dev/null || true
        [ -w "$DBG_MNT/drm_dp/fec_feature_enable" ] && echo 0 > "$DBG_MNT/drm_dp/fec_feature_enable" 2>/dev/null || true
        [ -w "$DBG_MNT/drm_dp/widebus_mode" ] && echo 1 > "$DBG_MNT/drm_dp/widebus_mode" 2>/dev/null || true
        [ -w "$DBG_MNT/drm_dp/ssc_enable" ] && echo 0 > "$DBG_MNT/drm_dp/ssc_enable" 2>/dev/null || true
        [ -w "$DBG_MNT/drm_dp/max_pclk_khz" ] && echo 675000 > "$DBG_MNT/drm_dp/max_pclk_khz" 2>/dev/null || true
        [ -w "$DBG_MNT/drm_dp/max_lclk_khz" ] && echo 810000 > "$DBG_MNT/drm_dp/max_lclk_khz" 2>/dev/null || true
        [ -w "$DBG_MNT/drm_dp/max_bw_code" ] && echo 30 > "$DBG_MNT/drm_dp/max_bw_code" 2>/dev/null || true
        [ -w "$DBG_MNT/drm_dp/link_bw_code" ] && echo 0 > "$DBG_MNT/drm_dp/link_bw_code" 2>/dev/null || true
        [ -w "$DBG_MNT/drm_dp/lane_count" ] && echo 0 > "$DBG_MNT/drm_dp/lane_count" 2>/dev/null || true
        [ -w "$DBG_MNT/drm_dp/connect_notification_delay_ms" ] && echo 500 > "$DBG_MNT/drm_dp/connect_notification_delay_ms" 2>/dev/null || true
        umount "$DBG_MNT" 2>/dev/null || true
    fi
    rmdir "$DBG_MNT" 2>/dev/null || true
fi

# Auto-enable external display on connect (avoids 5s dp_display_send_hpd_notification timeout)
if [ -z "$(getprop persist.sysui.disable_mirroring_confirmation_dialog 2>/dev/null)" ]; then
    setprop persist.sysui.disable_mirroring_confirmation_dialog true 2>/dev/null || true
fi

# Enable Android 16 native external display content mode management (live Mirror <-> Extend switching)
if [ -z "$(getprop persist.wm.debug.desktop_experience_devopts 2>/dev/null)" ]; then
    setprop persist.wm.debug.desktop_experience_devopts true 2>/dev/null || true
fi
if [ -z "$(getprop persist.wm.debug.desktop_mode_enforce_device_restrictions 2>/dev/null)" ]; then
    setprop persist.wm.debug.desktop_mode_enforce_device_restrictions false 2>/dev/null || true
fi
SHENG_DP_EOF
    chmod 0755 /data/adb/post-fs-data.d/11-sheng-dp-fix.sh
    chown 0:0 /data/adb/post-fs-data.d/11-sheng-dp-fix.sh
    chcon u:object_r:system_file:s0 /data/adb/post-fs-data.d/11-sheng-dp-fix.sh 2>/dev/null || true

    # Install external DP link stability guard & universal dock quirk DB if shipped in /system/etc/sheng
    if [ -f /system/etc/sheng/sheng-dp-guard.sh ]; then
        cp -f /system/etc/sheng/sheng-dp-guard.sh /data/adb/service.d/19-sheng-dp-guard.sh
        chmod 0755 /data/adb/service.d/19-sheng-dp-guard.sh
        chown 0:0 /data/adb/service.d/19-sheng-dp-guard.sh
        chcon u:object_r:system_file:s0 /data/adb/service.d/19-sheng-dp-guard.sh 2>/dev/null || true
    fi
    if [ -f /system/etc/sheng/dock_quirks.conf ]; then
        mkdir -p /data/adb/sheng-extdisplay
        if [ ! -f /data/adb/sheng-extdisplay/dock_quirks.conf ]; then
            cp -f /system/etc/sheng/dock_quirks.conf /data/adb/sheng-extdisplay/dock_quirks.conf
            chmod 0644 /data/adb/sheng-extdisplay/dock_quirks.conf
            chown 0:0 /data/adb/sheng-extdisplay/dock_quirks.conf
            chcon u:object_r:system_file:s0 /data/adb/sheng-extdisplay/dock_quirks.conf 2>/dev/null || true
        fi
    fi
    if [ -x /system/bin/sheng-dock-ctl ]; then
        mkdir -p /data/adb/sheng-extdisplay
        cp -f /system/bin/sheng-dock-ctl /data/adb/sheng-extdisplay/sheng-dock-ctl
        chmod 0755 /data/adb/sheng-extdisplay/sheng-dock-ctl
        chown 0:0 /data/adb/sheng-extdisplay/sheng-dock-ctl
        chcon u:object_r:system_file:s0 /data/adb/sheng-extdisplay/sheng-dock-ctl 2>/dev/null || true
    fi

    # Install external display 4-mode controller & fail-safe daemon if shipped in /system/etc/sheng
    if [ -f /system/etc/sheng/sheng-extdisplay-daemon.sh ]; then
        cp -f /system/etc/sheng/sheng-extdisplay-daemon.sh /data/adb/service.d/20-sheng-extdisplay.sh
        chmod 0755 /data/adb/service.d/20-sheng-extdisplay.sh
        chown 0:0 /data/adb/service.d/20-sheng-extdisplay.sh
        chcon u:object_r:system_file:s0 /data/adb/service.d/20-sheng-extdisplay.sh 2>/dev/null || true
    fi

    # Install global Win+P hotkey binary if shipped in /system_ext/bin or /system/bin
    for _winp_src in /system_ext/bin/sheng-winp-hotkey /system/bin/sheng-winp-hotkey; do
        if [ -x "$_winp_src" ]; then
            mkdir -p /data/adb/sheng-extdisplay
            cp -f "$_winp_src" /data/adb/sheng-extdisplay/sheng-winp-hotkey
            chmod 0755 /data/adb/sheng-extdisplay/sheng-winp-hotkey
            chown 0:0 /data/adb/sheng-extdisplay/sheng-winp-hotkey
            chcon u:object_r:system_file:s0 /data/adb/sheng-extdisplay/sheng-winp-hotkey 2>/dev/null || true
            break
        fi
    done

    # Install boot-time authenticated wireless ADB auto-enable helper if shipped
    if [ -f /system/etc/sheng/sheng-wireless-adb.sh ]; then
        cp -f /system/etc/sheng/sheng-wireless-adb.sh /data/adb/service.d/21-sheng-wireless-adb.sh
        chmod 0755 /data/adb/service.d/21-sheng-wireless-adb.sh
        chown 0:0 /data/adb/service.d/21-sheng-wireless-adb.sh
        chcon u:object_r:system_file:s0 /data/adb/service.d/21-sheng-wireless-adb.sh 2>/dev/null || true
    fi
}

seed_integrity_modules() {
    # A3: Seed PlayIntegrityFork & TrickyStore independently of .preseed_complete (NEVER touch keybox.xml)
    mkdir -p /data/adb/modules /data/adb/tricky_store
    if [ -d "${SOURCE_DIR}/modules/playintegrityfix" ] && [ ! -d "/data/adb/modules/playintegrityfix" ] && [ ! -d "/data/adb/modules_update/playintegrityfix" ]; then
        cp -af "${SOURCE_DIR}/modules/playintegrityfix" /data/adb/modules/
        rm -f /data/adb/modules/playintegrityfix/disable 2>/dev/null || true
    fi
    if [ -d "${SOURCE_DIR}/modules/tricky_store" ] && \
       [ ! -d "/data/adb/modules/tricky_store" ] && [ ! -d "/data/adb/modules_update/tricky_store" ] && \
       [ ! -d "/data/adb/modules/teesim" ] && [ ! -d "/data/adb/modules_update/teesim" ] && \
       [ ! -d "/data/adb/modules/ohmykeymint" ] && [ ! -d "/data/adb/modules_update/ohmykeymint" ]; then
        cp -af "${SOURCE_DIR}/modules/tricky_store" /data/adb/modules/
        rm -f /data/adb/modules/tricky_store/disable 2>/dev/null || true
    fi
    # Restore .apk.preseed -> .apk for tricky_store/service.apk (device.mk appends .preseed to %.apk)
    for f in /data/adb/modules/tricky_store/*.apk.preseed; do
        [ -f "$f" ] && mv -f "$f" "${f%.preseed}"
    done
    # Seed default TrickyStore target.txt / security_patch.txt only if absent (NEVER touch keybox.xml)
    for cfg in target.txt security_patch.txt; do
        if [ -f "${SOURCE_DIR}/tricky_store/${cfg}" ] && [ ! -f "/data/adb/tricky_store/${cfg}" ]; then
            cp -af "${SOURCE_DIR}/tricky_store/${cfg}" "/data/adb/tricky_store/${cfg}"
        fi
    done
    # Ensure Zygisk Next module.prop.orig & bin/zygiskd symlink exist and clear stale abort/injecting markers (#249/#250/#253)
    if [ -d /data/adb/modules/zygisksu ] && [ ! -f /data/adb/modules/zygisksu/module.prop.orig ]; then
        if [ -f "${SOURCE_DIR}/modules/zygisksu/module.prop.orig" ]; then
            cp -af "${SOURCE_DIR}/modules/zygisksu/module.prop.orig" /data/adb/modules/zygisksu/module.prop.orig 2>/dev/null || true
        elif [ -f /data/adb/modules/zygisksu/module.prop ]; then
            cp -af /data/adb/modules/zygisksu/module.prop /data/adb/modules/zygisksu/module.prop.orig 2>/dev/null || true
        fi
        chown 0:0 /data/adb/modules/zygisksu/module.prop.orig 2>/dev/null || true
        chmod 0644 /data/adb/modules/zygisksu/module.prop.orig 2>/dev/null || true
        chcon u:object_r:system_file:s0 /data/adb/modules/zygisksu/module.prop.orig 2>/dev/null || true
    fi
    if [ -x /data/adb/modules/zygisksu/bin/zygiskd64 ] && [ ! -L /data/adb/modules/zygisksu/bin/zygiskd ]; then
        ln -sf ./zygiskd64 /data/adb/modules/zygisksu/bin/zygiskd 2>/dev/null || true
    fi
    rm -f /data/adb/zygisksu/.abort_msg /data/adb/zygisksu/.injecting /data/adb/modules/vector 2>/dev/null || true

    if [ -d /data/adb/modules/playintegrityfix ]; then
        chmod 0755 /data/adb/modules/playintegrityfix /data/adb/modules/playintegrityfix/zygisk 2>/dev/null || true
        chmod 0644 /data/adb/modules/playintegrityfix/*.prop /data/adb/modules/playintegrityfix/*.dex /data/adb/modules/playintegrityfix/*.txt 2>/dev/null || true
        chmod 0755 /data/adb/modules/playintegrityfix/*.sh /data/adb/modules/playintegrityfix/zygisk/* 2>/dev/null || true
        chown -R 0:0 /data/adb/modules/playintegrityfix 2>/dev/null || true
        chcon -R u:object_r:system_file:s0 /data/adb/modules/playintegrityfix 2>/dev/null || true
    fi
    if [ -d /data/adb/modules/tricky_store ]; then
        chmod 0755 /data/adb/modules/tricky_store 2>/dev/null || true
        chmod 0644 /data/adb/modules/tricky_store/*.prop /data/adb/modules/tricky_store/*.apk /data/adb/modules/tricky_store/*.rule \
                   /data/adb/modules/tricky_store/machikado /data/adb/modules/tricky_store/mazoku 2>/dev/null || true
        chmod 0755 /data/adb/modules/tricky_store/daemon /data/adb/modules/tricky_store/*.sh /data/adb/modules/tricky_store/libtricky_store.so 2>/dev/null || true
        chown -R 0:0 /data/adb/modules/tricky_store 2>/dev/null || true
        chcon -R u:object_r:system_file:s0 /data/adb/modules/tricky_store 2>/dev/null || true
    fi
    chmod 0755 /data/adb/tricky_store 2>/dev/null || true
    chmod 0644 /data/adb/tricky_store/target.txt /data/adb/tricky_store/security_patch.txt 2>/dev/null || true
    chown -R 0:0 /data/adb/tricky_store 2>/dev/null || true
}

sync_sheng_desktop_scripts
seed_integrity_modules

# If already seeded and both modules present, start daemon and exit cleanly
if [ -f "${PRESEED_MARKER}" ] && [ -d "/data/adb/modules/zygisk_vector" ] && [ -d "/data/adb/modules/zygisksu" ]; then
    start_magiskd
    exit 0
fi

# Ensure preseed source exists in system image
if [ ! -d "${SOURCE_DIR}" ]; then
    echo "[!] Magisk preseed directory not found: ${SOURCE_DIR}" >&2
    exit 0
fi

echo "[+] Initializing Magisk preseed environment..."

# Create necessary /data/adb directories
mkdir -p /data/adb/modules
mkdir -p /data/adb/zygisksu
mkdir -p /data/adb/lspd/config
mkdir -p /data/adb/post-fs-data.d
mkdir -p /data/adb/service.d

# 1. Copy Magisk modules (Zygisk Next & Vector v2.2)
if [ -d "${SOURCE_DIR}/modules/zygisksu" ]; then
    cp -af "${SOURCE_DIR}/modules/zygisksu" /data/adb/modules/
fi

if [ -d "${SOURCE_DIR}/modules/zygisk_vector" ]; then
    cp -af "${SOURCE_DIR}/modules/zygisk_vector" /data/adb/modules/
fi

# 2. Copy Zygisk Next stealth flags (denylist_enforce=2, linker=1, memory_type=1, no_mount_znctl)
if [ -d "${SOURCE_DIR}/zygisksu" ]; then
    cp -af "${SOURCE_DIR}/zygisksu/." /data/adb/zygisksu/
fi

# 3. Copy Vector modules configuration database
if [ -f "${SOURCE_DIR}/lspd/config/modules_config.db" ]; then
    cp -af "${SOURCE_DIR}/lspd/config/modules_config.db" /data/adb/lspd/config/modules_config.db
fi

# 4. Initialize Magisk database if not present (zygisk=0, denylist=0)
if [ ! -f /data/adb/magisk.db ] && [ -f "${SOURCE_DIR}/magisk.db" ]; then
    cp -af "${SOURCE_DIR}/magisk.db" /data/adb/magisk.db
fi

# 5. Seed Magisk APK for recovery / manager installation
if [ -f "${SOURCE_DIR}/Magisk.apk" ]; then
    cp -af "${SOURCE_DIR}/Magisk.apk" /data/adb/magisk.apk
elif [ -f "${SOURCE_DIR}/Magisk.apk.preseed" ]; then
    cp -af "${SOURCE_DIR}/Magisk.apk.preseed" /data/adb/magisk.apk
fi

# Restore .apk extension for files copied with .preseed suffix (including nested modules)
for f in /data/adb/modules/zygisk_vector/*.apk.preseed /data/adb/modules/zygisk_vector/*/*.apk.preseed; do
    if [ -f "$f" ]; then
        mv -f "$f" "${f%.preseed}"
    fi
done

# Ensure Vector modules directory exists
mkdir -p /data/adb/modules/zygisk_vector/modules

# 6. Install Magisk App on boot completion as a regular user app to register mgr_uid with magiskd
cat << 'EOF' > /data/adb/service.d/00-install-magisk-apk.sh
#!/system/bin/sh
while [ "$(getprop sys.boot_completed)" != "1" ]; do
    sleep 2
done
if ! pm list packages 2>/dev/null | grep -q "^package:com\.topjohnwu\.magisk$"; then
    if [ -f /data/adb/magisk.apk ]; then
        APK_SIZE="$(stat -c %s /data/adb/magisk.apk 2>/dev/null || echo 0)"
        if [ "$APK_SIZE" -gt 0 ]; then
            cat /data/adb/magisk.apk | pm install -r -g -S "$APK_SIZE" >/dev/null 2>&1 || true
        fi
    fi
fi
EOF
chmod 0755 /data/adb/service.d/00-install-magisk-apk.sh

# 6b. Install Privacy AppOps soft-denial script (FEAT-09 Layer 1)
cat << 'EOF' > /data/adb/service.d/10-privacy-appops.sh
#!/system/bin/sh
while [ "$(getprop sys.boot_completed)" != "1" ]; do
    sleep 2
done

MARKET="com.xiaomi.market"

# AppOps Soft-Denial (MODE_IGNORED) for 13 sensitive operations
for op in RUN_ANY_IN_BACKGROUND RUN_IN_BACKGROUND GET_USAGE_STATS \
          COARSE_LOCATION FINE_LOCATION MONITOR_LOCATION MONITOR_HIGH_POWER_LOCATION \
          READ_PHONE_STATE READ_PRIVILEGED_PHONE_STATE READ_CLIPBOARD \
          SYSTEM_ALERT_WINDOW READ_CALENDAR WRITE_CALENDAR; do
    cmd appops set ${MARKET} ${op} ignore 2>/dev/null || true
done

# Restrict background standby bucket
am set-standby-bucket ${MARKET} restricted 2>/dev/null || cmd usage-stats set-standby-bucket ${MARKET} restricted 2>/dev/null || true
EOF

chmod 0755 /data/adb/service.d/10-privacy-appops.sh

# 7. Remove any accidental disable flags
rm -f /data/adb/modules/zygisksu/disable
rm -f /data/adb/modules/zygisk_vector/disable
rm -f /data/adb/modules/vector/disable 2>/dev/null || true


# 8. Set strict directory and executable permissions
chmod 0700 /data/adb
chmod 0755 /data/adb/modules
chmod 0755 /data/adb/zygisksu
chmod 0755 /data/adb/lspd
chmod 0755 /data/adb/lspd/config
chmod 0755 /data/adb/post-fs-data.d
chmod 0755 /data/adb/service.d

find /data/adb/modules -type d -exec chmod 0755 {} +
find /data/adb/modules -type f -exec chmod 0644 {} +

# Executable bits for Zygisk Next
if [ -d /data/adb/modules/zygisksu ]; then
    chmod 0755 /data/adb/modules/zygisksu/bin/* 2>/dev/null || true
    chmod 0755 /data/adb/modules/zygisksu/*.sh 2>/dev/null || true
fi

# Executable bits for Vector
if [ -d /data/adb/modules/zygisk_vector ]; then
    chmod 0755 /data/adb/modules/zygisk_vector/bin/* 2>/dev/null || true
    chmod 0755 /data/adb/modules/zygisk_vector/zygisk/* 2>/dev/null || true
    chmod 0755 /data/adb/modules/zygisk_vector/daemon 2>/dev/null || true
    chmod 0755 /data/adb/modules/zygisk_vector/cli 2>/dev/null || true
    chmod 0755 /data/adb/modules/zygisk_vector/*.sh 2>/dev/null || true
fi

# 9. Ensure ownership and SELinux contexts
chown 0:0 /data/adb 2>/dev/null || true
chown -R 0:0 /data/adb/modules /data/adb/zygisksu /data/adb/lspd /data/adb/service.d /data/adb/post-fs-data.d 2>/dev/null || true
if [ -f /data/adb/magisk.db ]; then
    chown 0:0 /data/adb/magisk.db
    chmod 0644 /data/adb/magisk.db
fi
if [ -f /data/adb/magisk.apk ]; then
    chown 0:0 /data/adb/magisk.apk
    chmod 0644 /data/adb/magisk.apk
fi

# Relabel for SELinux compliance
chcon -R u:object_r:system_file:s0 /data/adb/modules /data/adb/zygisksu /data/adb/lspd /data/adb/service.d /data/adb/post-fs-data.d /data/adb/magisk.db /data/adb/magisk.apk 2>/dev/null || true

# Write completion marker
touch "${PRESEED_MARKER}"
chmod 0644 "${PRESEED_MARKER}"

start_magiskd

echo "[+] Magisk preseed environment populated successfully."
exit 0
