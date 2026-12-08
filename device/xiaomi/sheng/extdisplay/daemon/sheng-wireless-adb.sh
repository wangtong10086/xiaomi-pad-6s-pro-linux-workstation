#!/system/bin/sh
# Xiaomi Pad 6S Pro (sheng) Authenticated Native Wireless Debugging Auto-Enable & Guard
# Enables Android's native TLS Wireless Debugging (adb_wifi_enabled=1, _adb-tls-connect._tcp)
# on boot AND re-enables it automatically whenever Wi-Fi reconnects/wakes on a trusted AP
# already saved in /data/misc/adb/adb_temp_keys.xml.
# Preserves paired keys, never exposes unauthenticated TCP 5555, and never disturbs active sessions.

LOG_TAG="sheng-wireless-adb"
PID_FILE="/dev/sheng-wireless-adb.pid"

# Keep monitor in root cgroup so Linux GUI freeze never stops it
[ -w /sys/fs/cgroup/cgroup.procs ] && echo $$ > /sys/fs/cgroup/cgroup.procs 2>/dev/null || true

# Single-instance guard
if [ -r "$PID_FILE" ]; then
    _old_pid="$(cat "$PID_FILE" 2>/dev/null || true)"
    if [ -n "$_old_pid" ] && [ "$_old_pid" != "$$" ] && [ -r "/proc/$_old_pid/cmdline" ]; then
        if tr '\0' ' ' <"/proc/$_old_pid/cmdline" 2>/dev/null | grep -q "wireless-adb"; then
            exit 0
        fi
    fi
fi
echo $$ > "$PID_FILE" 2>/dev/null || true
trap 'rm -f "$PID_FILE" 2>/dev/null || true; exit 0' INT TERM HUP

UNTRUSTED_BSSID=""

has_wifi_ipv4() {
    ip -4 -o addr show dev wlan0 2>/dev/null | grep -q 'inet '
}

get_tls_port() {
    getprop service.adb.tls.port 2>/dev/null
}

is_tls_active() {
    local _p
    _p="$(get_tls_port)"
    [ -n "$_p" ] && [ "$_p" -gt 0 ] 2>/dev/null
}

get_current_bssid() {
    cmd wifi status 2>/dev/null | sed -n 's/.*BSSID: \([0-9a-fA-F:]*\).*/\1/p' | head -n 1
}

try_enable_wireless_adb() {
    # Fast-path: never touch active TLS wireless debugging sessions
    if is_tls_active; then
        UNTRUSTED_BSSID=""
        return 0
    fi

    # Only act if Developer Options & ADB are enabled and a trusted Wi-Fi AP keystore exists
    if [ "$(settings get global development_settings_enabled 2>/dev/null)" != "1" ] || \
       [ "$(settings get global adb_enabled 2>/dev/null)" != "1" ]; then
        return 1
    fi
    if [ ! -s /data/misc/adb/adb_temp_keys.xml ]; then
        return 1
    fi

    # Disable 7-day ADB key expiry so paired host keys survive indefinitely
    if [ "$(settings get global adb_allowed_connection_time 2>/dev/null)" != "0" ]; then
        settings put global adb_allowed_connection_time 0 >/dev/null 2>&1 || true
    fi

    local _bssid
    _bssid="$(get_current_bssid)"
    if [ -n "$_bssid" ] && [ "$_bssid" = "$UNTRUSTED_BSSID" ]; then
        return 1
    fi

    # Allow WifiService/AdbDebuggingManager a moment to register current BSSID after reconnect
    sleep 2
    if is_tls_active; then
        UNTRUSTED_BSSID=""
        return 0
    fi

    local _attempt _chk _port
    for _attempt in 1 2; do
        settings put global adb_wifi_enabled 1 >/dev/null 2>&1 || true
        for _chk in 1 2 3 4; do
            sleep 2
            _port="$(get_tls_port)"
            if [ -n "$_port" ] && [ "$_port" -gt 0 ] 2>/dev/null; then
                UNTRUSTED_BSSID=""
                log -t "$LOG_TAG" "Enabled native TLS wireless ADB on port=${_port} (bssid=${_bssid:-unknown}, attempt=${_attempt})"
                return 0
            fi
            if [ "$(settings get global adb_wifi_enabled 2>/dev/null)" = "0" ]; then
                # Android explicitly rejected auto-enable on this AP; remember BSSID until network changes
                if [ -n "$_bssid" ]; then
                    UNTRUSTED_BSSID="$_bssid"
                fi
                log -t "$LOG_TAG" "Current Wi-Fi AP (${_bssid:-unknown}) not trusted by AdbDebuggingManager; pausing until reconnect"
                return 1
            fi
        done
        sleep 2
    done

    log -t "$LOG_TAG" "Wireless ADB enable attempt finished without active TLS port (bssid=${_bssid:-unknown})"
    return 1
}

run_wireless_adb_daemon() {
    # Wait for Android boot completion
    local _w=0
    while [ "$(getprop sys.boot_completed 2>/dev/null)" != "1" ]; do
        sleep 2
        _w=$((_w + 1))
        [ "$_w" -ge 120 ] && break
    done

    # Initial boot wait (up to 60s) for wlan0 IPv4
    local _i=0
    while [ "$_i" -lt 30 ]; do
        if has_wifi_ipv4; then
            break
        fi
        sleep 2
        _i=$((_i + 1))
    done

    if has_wifi_ipv4; then
        if is_tls_active; then
            log -t "$LOG_TAG" "Native TLS wireless ADB already active on port=$(get_tls_port)"
        else
            try_enable_wireless_adb || true
        fi
    fi

    # Lightweight persistent monitor: zero heavy queries while TLS port is live;
    # re-enables cleanly if Wi-Fi drops/reconnects or AdbDebuggingManager disables adb_wifi_enabled.
    local _wifi_was_down=0
    while true; do
        if ! has_wifi_ipv4; then
            _wifi_was_down=1
            UNTRUSTED_BSSID=""
            sleep 10
            continue
        fi

        if is_tls_active; then
            _wifi_was_down=0
            UNTRUSTED_BSSID=""
            sleep 10
            continue
        fi

        if [ "$_wifi_was_down" -eq 1 ]; then
            _wifi_was_down=0
            sleep 2
        fi
        try_enable_wireless_adb || true
        sleep 10
    done
}

# Run directly in foreground under Magisk service.d (launched in parallel on boot).
run_wireless_adb_daemon
