#!/system/bin/sh
# Extract the directory path and change directory
MODDIR="${0%/*}"
cd "$MODDIR" || exit 1
echo $$ > /sys/fs/cgroup/cgroup.procs 2>/dev/null || true

# Start the daemon directly in the background within a private mount namespace and new session
env MODDIR="$MODDIR" /system/bin/setsid /system/bin/sh -c 'echo $$ > /sys/fs/cgroup/cgroup.procs 2>/dev/null || true; if [ -x /data/adb/magisk/busybox ]; then exec /data/adb/magisk/busybox unshare --propagation slave -m "$MODDIR/daemon" --system-server-max-retry=0 "$@"; else exec unshare -m "$MODDIR/daemon" --system-server-max-retry=0 "$@"; fi' sh "$@" </dev/null >/dev/null 2>&1 &
sleep 0.2 2>/dev/null || sleep 1
