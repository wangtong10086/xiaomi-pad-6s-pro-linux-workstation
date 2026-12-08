#!/system/bin/sh
# ==============================================================================
# FEAT-09 Layer 1: AppOps & Permission Soft-Denial Enforcement
# Authoritative Source: ORIGINAL_REQUEST.md §R3, PROJECT.md FEAT-09
# ==============================================================================

# Wait until system server is responsive and boot completed
while [ "$(getprop sys.boot_completed)" != "1" ]; do
    sleep 1
done

MARKET="com.xiaomi.market"
TOUCHSERVICE="com.xiaomi.touchservice"

# AppOps Soft-Denial (MODE_IGNORED) across all sensitive operations
for op in RUN_ANY_IN_BACKGROUND RUN_IN_BACKGROUND GET_USAGE_STATS LOADER_USAGE_STATS \
          COARSE_LOCATION FINE_LOCATION MONITOR_LOCATION MONITOR_HIGH_POWER_LOCATION \
          READ_PHONE_STATE READ_PRIVILEGED_PHONE_STATE READ_DEVICE_IDENTIFIERS \
          READ_CLIPBOARD WRITE_CLIPBOARD SYSTEM_ALERT_WINDOW \
          READ_CALENDAR WRITE_CALENDAR RECORD_AUDIO CAMERA \
          READ_CONTACTS WRITE_CONTACTS GET_ACCOUNTS PROJECT_MEDIA \
          READ_MEDIA_IMAGES READ_MEDIA_VIDEO READ_MEDIA_AUDIO; do
    cmd appops set ${MARKET} ${op} ignore 2>/dev/null || true
    cmd appops set ${TOUCHSERVICE} ${op} ignore 2>/dev/null || true
done

# Revoke dangerous runtime permissions on Xiaomi Market
for perm in android.permission.RECORD_AUDIO \
            android.permission.READ_CALENDAR \
            android.permission.WRITE_CALENDAR \
            android.permission.GET_ACCOUNTS \
            android.permission.READ_PHONE_STATE \
            android.permission.ACCESS_COARSE_LOCATION \
            android.permission.ACCESS_FINE_LOCATION \
            android.permission.READ_EXTERNAL_STORAGE \
            android.permission.WRITE_EXTERNAL_STORAGE; do
    pm revoke ${MARKET} ${perm} 2>/dev/null || true
done

# Restrict background standby bucket
am set-standby-bucket ${MARKET} restricted 2>/dev/null || cmd usage-stats set-standby-bucket ${MARKET} restricted 2>/dev/null || true
am set-standby-bucket ${TOUCHSERVICE} restricted 2>/dev/null || cmd usage-stats set-standby-bucket ${TOUCHSERVICE} restricted 2>/dev/null || true

# FEAT-05: Ensure official Linux Terminal app is enabled and AVF daemon is responsive
if [ -x /data/adb/magisk/magisk ]; then
    /data/adb/magisk/magisk resetprop ro.boot.hypervisor.vm.supported 1 2>/dev/null || true
    /data/adb/magisk/magisk resetprop ro.boot.hypervisor.version gunyah 2>/dev/null || true
elif [ -x /system/bin/magisk ]; then
    /system/bin/magisk resetprop ro.boot.hypervisor.vm.supported 1 2>/dev/null || true
    /system/bin/magisk resetprop ro.boot.hypervisor.version gunyah 2>/dev/null || true
fi
chmod 666 /dev/gunyah 2>/dev/null || true
pm enable com.android.virtualization.terminal 2>/dev/null || true
start virtualizationservice 2>/dev/null || true

# Disable crash-prone third-party gamecenter preload FileProvider
pm disable com.xiaomi.market/androidx.core.content.FileProvider 2>/dev/null || true

# Ensure Vector daemon is active
if ! pidof vectord >/dev/null 2>&1; then
    if [ -f /data/adb/modules/zygisk_vector/service.sh ]; then
        sh /data/adb/modules/zygisk_vector/service.sh 2>/dev/null || true
    fi
fi

