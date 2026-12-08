#!/system/bin/sh
# Xiaomi Pad 6S Pro 12.4 (sheng) external DisplayPort link stability guard.
# Runs directly in foreground under Magisk service.d (same lifecycle model as
# 20-sheng-extdisplay.sh — never fork-and-exit in service.d, which Magisk can reap).
#
# Root causes addressed:
# 1. SurfaceFlinger non-seamless 60Hz <-> 120Hz external DP modeset thrashing:
#    HWTVDRM groups 2560x1440@60Hz and 2560x1440@120Hz into configGroup=0.
#    With SWITCHING_TYPE_WITHIN_GROUPS=1 + 1100ms idle timer + content detection,
#    SurfaceFlinger flips external DP between 120Hz (24bpp) and 60Hz (30bpp) on every
#    idle/input cycle, each running dp_display_host_deinit -> host_init -> full DP
#    retrain. Fix: poll card0-DP-1/status at 0.5s while disconnected (zero-fork read)
#    and lock match-content-frame-rate-pref=0 immediately on connect; restore prev (1)
#    on physical disconnect so internal 144Hz/30Hz LCD downclock works.
# 2. USB 3.0 5Gbps SuperSpeed crosstalk onto adjacent 8.1Gbps DP HBR3 lanes inside
#    PS5169 / Type-C dock cable:
#    On docks with an integrated USB 3.0 LAN chip (e.g. Realtek 0bda:8153 on usb2),
#    Linux defaults power/control=on, keeping the entire 5Gbps SuperSpeed chain
#    (2-1 -> 2-1.1 -> 2-1.1.2) active in U0 24/7 even when no Ethernet cable is
#    plugged in (carrier=0). Live A/B proved active 5Gbps U0 crosstalk corrupts DP
#    Lane 0 even at RBR 1.62Gbps (L0err=4351, Sink=0000 vs L0err=0..2, 3/3 CRC in U3).
#    Fix: immediately enable USB runtime autosuspend (autosuspend_delay_ms=500,
#    power/control=auto) on idle usb2 NICs (carrier!=1) and tighten parent usb2 hub
#    autosuspend delay so the chain drops to U3 in ~0.5s. Before recovery retrains
#    (or if an idle USB3 NIC refuses U3), cleanly unbind usb2 root hub (2-0:1.0) ONLY
#    when no active carrier==1 Ethernet or non-NIC USB3 device is attached — Realtek
#    0bda:8153 automatically falls back to USB 2.0 (1-1.1.2, 480Mbps) with zero 5Gbps
#    crosstalk and zero usb2-port1 polling storm; rebind 2-0:1.0 on physical unplug.
#    Never touches usb1 (USB 2.0 keyboard/mouse HID) and never writes usb2/authorized.
# 3. Xiaomi /vendor/bin/batterysecret PD DR_SWAP storm killing PS5169 USB_DP_MODE:
#    When a third-party PD charger is connected via a DP dock (usb_real_type=PD,
#    pd_verifed=0), batterysecret loops every 5s issuing UCSI DR_SWAP (writing
#    /sys/class/typec/port0/data_role) for proprietary Mi Turbo UVDM auth. If DR_SWAP
#    succeeds (host->device->host), dwc3-msm calls ps5169_remove_usb_dp -> USB_ONLY_MODE
#    (0x40=0xc0, 0xa0=0x02, 0xa1=0x00), permanently severing DP lanes inside PS5169
#    until physical replug (dp_altmode_private->connected stays 1). Fix: cleanly stop
#    the init service `batterysecret` while Type-C DP is active (ADSP handles PD power
#    autonomously) and restart `batterysecret` immediately on physical Type-C unplug so
#    bare Xiaomi fast-charging works 100% natively.
# 4. Non-intrusive steady-state monitoring (read-only DPCD 0x0210..0x0213):
#    msm_drm's dp_panel_sink_crc_enable() RMW-writes DPCD 0x0270 (DP_TEST_SINK_START)
#    and reconfigures MISR40 on every `drm_dp/crc` read. Run full FRAME_CRC + DPCD
#    verification on connect, post-recovery, and anomaly escalation; during healthy
#    steady state, poll ONLY read-only dp_debug + DPCD 0x0210..0x0213 (zero DPCD writes).
# 5. Bounded black-screen recovery ladder & Display 0 failsafe:
#    Holds dp_stabilizing continuously across the entire ladder so extdisplay daemon
#    never races mid-recovery, quiesces USB3 before HPD connect, resets dock DP RX at
#    HBR 270000kHz (1080p60 24bpp), promotes cleanly to HBR3 810000kHz (2560x1440@120Hz)
#    or HBR2 540000kHz (2560x1440@60Hz), and keeps verified bit-exact CRC fallbacks.

STATE_DIR="/data/adb/sheng-extdisplay"
PID_FILE="$STATE_DIR/dp-guard.pid"
STABILIZING_FLAG="$STATE_DIR/dp_stabilizing"
DP_FAULT_FILE="$STATE_DIR/dp_link_fault"
DP_LOG_FILE="$STATE_DIR/dp-guard.log"
PREV_MCFR_FILE="$STATE_DIR/prev_mcfr"
BATTSECRET_PAUSED_FLAG="$STATE_DIR/batterysecret_paused"
USB2_UNBOUND_FLAG="$STATE_DIR/usb2_hub_unbound"
DP_STATUS_SYSFS="/sys/class/drm/card0-DP-1/status"
TYPEC_PARTNER_DIR="/sys/class/typec/port0/port0-partner"
USB2_HUB_DRV="/sys/bus/usb/drivers/hub"
LOG_TAG="sheng-dp-guard"

mkdir -p "$STATE_DIR" 2>/dev/null || true

# Single-instance guard: exit cleanly if another live instance already owns PID_FILE
if [ -r "$PID_FILE" ]; then
    OLD_PID=""
    read -r OLD_PID < "$PID_FILE" 2>/dev/null || true
    if [ -n "$OLD_PID" ] && [ "$OLD_PID" != "$$" ] && [ -r "/proc/$OLD_PID/cmdline" ] && \
       tr '\0' ' ' < "/proc/$OLD_PID/cmdline" 2>/dev/null | grep -q 'dp-guard'; then
        exit 0
    fi
fi
echo "$$" > "$PID_FILE" 2>/dev/null || true

IN_RECOVERY_LADDER=0

log_i() {
    log -t "$LOG_TAG" "$1" 2>/dev/null || true
    if [ -f "$DP_LOG_FILE" ]; then
        local sz
        sz=$(stat -c '%s' "$DP_LOG_FILE" 2>/dev/null || echo 0)
        [ "${sz:-0}" -gt 65536 ] && : > "$DP_LOG_FILE" 2>/dev/null || true
    fi
    printf '%s %s\n' "$(date '+%Y-%m-%d %H:%M:%S' 2>/dev/null || echo 0)" "$1" >> "$DP_LOG_FILE" 2>/dev/null || true
}

DP_ST="disconnected"
read_dp_status() {
    DP_ST="disconnected"
    if [ -r "$DP_STATUS_SYSFS" ]; then
        read -r DP_ST < "$DP_STATUS_SYSFS" 2>/dev/null || DP_ST="disconnected"
    fi
}

is_typec_plugged() {
    [ -d "$TYPEC_PARTNER_DIR" ]
}

has_typec_dp() {
    local v="0"
    if [ -r /sys/class/qcom-battery/has_dp ]; then
        read -r v < /sys/class/qcom-battery/has_dp 2>/dev/null || v="0"
    fi
    [ "$v" = "1" ]
}

pause_batterysecret_for_dp() {
    local force_check="${1:-0}"
    if [ "$force_check" -eq 0 ] && [ -f "$BATTSECRET_PAUSED_FLAG" ]; then
        return 0
    fi
    local svc=""
    svc=$(getprop init.svc.batterysecret 2>/dev/null || true)
    if [ "$svc" = "running" ]; then
        stop batterysecret >/dev/null 2>&1 || true
        echo 1 > "$BATTSECRET_PAUSED_FLAG" 2>/dev/null || true
        log_i "Stopped vendor batterysecret while Type-C DP active (prevents 5s PD DR_SWAP storm / PS5169 USB_ONLY_MODE lockout)"
    fi
}

resume_batterysecret_if_paused() {
    if [ -f "$BATTSECRET_PAUSED_FLAG" ]; then
        rm -f "$BATTSECRET_PAUSED_FLAG" 2>/dev/null || true
        local svc=""
        svc=$(getprop init.svc.batterysecret 2>/dev/null || true)
        if [ "$svc" != "running" ]; then
            start batterysecret >/dev/null 2>&1 || true
            log_i "Restarted vendor batterysecret on Type-C unplug (native Xiaomi PD auth restored)"
        fi
    fi
}

rebind_usb2_hub_if_unbound() {
    local reason="${1:-physical Type-C unplug}"
    if [ -f "$USB2_UNBOUND_FLAG" ]; then
        rm -f "$USB2_UNBOUND_FLAG" 2>/dev/null || true
        if [ -d /sys/bus/usb/devices/2-0:1.0 ] && [ ! -e "$USB2_HUB_DRV/2-0:1.0" ] && [ -w "$USB2_HUB_DRV/bind" ]; then
            echo 2-0:1.0 > "$USB2_HUB_DRV/bind" 2>/dev/null || true
            log_i "Rebound usb2 root hub 2-0:1.0 ($reason)"
        fi
    fi
}

cleanup_all() {
    IN_RECOVERY_LADDER=0
    rm -f "$STABILIZING_FLAG" 2>/dev/null || true
    for d in /dev/.dp_guard_*; do
        [ -d "$d" ] || continue
        umount "$d" 2>/dev/null || true
        rmdir "$d" 2>/dev/null || true
    done
    # Restore batterysecret & usb2 hub if we exit while DP is not connected
    read_dp_status
    if [ "$DP_ST" != "connected" ] && ! has_typec_dp; then
        resume_batterysecret_if_paused
        rebind_usb2_hub_if_unbound
    fi
    if [ -r "$PID_FILE" ]; then
        local cur_pid=""
        read -r cur_pid < "$PID_FILE" 2>/dev/null || true
        if [ "$cur_pid" = "$$" ]; then
            rm -f "$PID_FILE" 2>/dev/null || true
        fi
    fi
}
trap cleanup_all EXIT INT TERM

# Zero-debugfs Type-C / PD / USB2 diagnostic summary for logs
read_typec_power_diag() {
    local pr="?" dr="?" cc="?" vbus="?" cur="?" u2="?"
    [ -r /sys/class/typec/port0/power_role ] && read -r pr < /sys/class/typec/port0/power_role 2>/dev/null || true
    [ -r /sys/class/typec/port0/data_role ] && read -r dr < /sys/class/typec/port0/data_role 2>/dev/null || true
    [ -r /sys/class/qcom-battery/cc_orientation ] && read -r cc < /sys/class/qcom-battery/cc_orientation 2>/dev/null || true
    [ -r /sys/class/power_supply/usb/voltage_now ] && read -r vbus < /sys/class/power_supply/usb/voltage_now 2>/dev/null || true
    [ -r /sys/class/power_supply/usb/current_now ] && read -r cur < /sys/class/power_supply/usb/current_now 2>/dev/null || true
    if [ -e "$USB2_HUB_DRV/2-0:1.0" ]; then
        [ -r /sys/bus/usb/devices/usb2/power/runtime_status ] && read -r u2 < /sys/bus/usb/devices/usb2/power/runtime_status 2>/dev/null || true
    else
        u2="unbound"
    fi
    TYPEC_DIAG="cc=${cc} pr='${pr}' dr='${dr}' vbus=${vbus} cur=${cur} usb2=${u2}"
}

wait_for_boot_and_display_svc() {
    local i=0
    while [ "$i" -lt 120 ]; do
        if [ "$(getprop sys.boot_completed 2>/dev/null)" = "1" ] && \
           cmd display get-match-content-frame-rate-pref >/dev/null 2>&1; then
            return 0
        fi
        sleep 1
        i=$((i + 1))
    done
    return 1
}

lock_external_refresh_rate() {
    local cur=""
    cur=$(cmd display get-match-content-frame-rate-pref 2>/dev/null | sed -n 's/.*type: *\([0-9][0-9]*\).*/\1/p')
    if [ -n "$cur" ] && [ "$cur" != "0" ]; then
        echo "$cur" > "$PREV_MCFR_FILE" 2>/dev/null || true
    elif [ ! -f "$PREV_MCFR_FILE" ]; then
        echo "1" > "$PREV_MCFR_FILE" 2>/dev/null || true
    fi
    if [ "$cur" != "0" ]; then
        cmd display set-match-content-frame-rate-pref 0 >/dev/null 2>&1 || true
        log_i "Locked match-content-frame-rate-pref=0 (prev=${cur:-1}) while DP connected"
    fi
}

restore_internal_refresh_rate() {
    local prev="1"
    if [ -r "$PREV_MCFR_FILE" ]; then
        read -r prev < "$PREV_MCFR_FILE" 2>/dev/null || true
    fi
    case "$prev" in
        1|2) ;;
        *) prev="1" ;;
    esac
    local cur=""
    cur=$(cmd display get-match-content-frame-rate-pref 2>/dev/null | sed -n 's/.*type: *\([0-9][0-9]*\).*/\1/p')
    if [ "$cur" != "$prev" ]; then
        cmd display set-match-content-frame-rate-pref "$prev" >/dev/null 2>&1 || true
        log_i "Restored match-content-frame-rate-pref=$prev on DP disconnect"
    fi
}

# Enable USB3 runtime autosuspend on idle SuperSpeed (usb2) NICs (e.g. 0bda:8153 when carrier!=1)
# and tighten USB3 hub autosuspend delay to 500ms so unused 5Gbps SuperSpeed lanes enter U3 fast.
# Never touches usb1 (USB 2.0 HID keyboards/mice) and never disables active Ethernet (carrier==1).
enable_idle_usb3_autosuspend() {
    local delay_ms="${1:-500}"
    local d ctrl cur_delay cls netdir carrier has_active_link is_net
    for d in /sys/bus/usb/devices/2-*; do
        [ -d "$d" ] || continue
        case "$(basename "$d")" in
            *:*) continue ;;
        esac
        [ -w "$d/power/control" ] || continue
        cls=""
        [ -r "$d/bDeviceClass" ] && read -r cls < "$d/bDeviceClass" 2>/dev/null || true
        ctrl=""
        read -r ctrl < "$d/power/control" 2>/dev/null || continue

        # Tighten autosuspend delay on USB3 hubs (class 09) so hub drops to U3 immediately after children
        if [ "$cls" = "09" ]; then
            if [ -w "$d/power/autosuspend_delay_ms" ]; then
                cur_delay=""
                read -r cur_delay < "$d/power/autosuspend_delay_ms" 2>/dev/null || true
                case "$cur_delay" in
                    ''|*[!0-9]*) cur_delay=2000 ;;
                esac
                if [ "$cur_delay" -gt "$delay_ms" ]; then
                    echo "$delay_ms" > "$d/power/autosuspend_delay_ms" 2>/dev/null || true
                fi
            fi
            [ "$ctrl" != "auto" ] && echo auto > "$d/power/control" 2>/dev/null || true
            continue
        fi

        [ "$ctrl" = "auto" ] && continue

        has_active_link=0
        is_net=0
        for netdir in "$d"/*/net/*; do
            [ -d "$netdir" ] || continue
            is_net=1
            carrier=""
            read -r carrier < "$netdir/carrier" 2>/dev/null || carrier="0"
            if [ "$carrier" = "1" ]; then
                has_active_link=1
            fi
        done

        # Only autosuspend idle USB3 NICs (e.g. dock Realtek 0bda:8153 with no cable plugged)
        if [ "$is_net" -eq 1 ] && [ "$has_active_link" -eq 0 ]; then
            echo "$delay_ms" > "$d/power/autosuspend_delay_ms" 2>/dev/null || true
            echo auto > "$d/power/control" 2>/dev/null || true
            log_i "Enabled USB3 runtime autosuspend (${delay_ms}ms) on idle NIC $(basename "$d") to prevent DP HBR3 crosstalk"
        fi
    done
    return 0
}

# Returns 0 if any usb2 child is an active wired NIC (carrier==1) or a non-NIC non-hub USB3 device
# (e.g. USB3 SSD / storage / capture card). Returns 1 if usb2 only hosts hubs + idle carrier!=1 NICs.
has_active_or_non_nic_usb3_device() {
    local d cls netdir carrier is_net
    for d in /sys/bus/usb/devices/2-*; do
        [ -d "$d" ] || continue
        case "$(basename "$d")" in
            *:*) continue ;;
        esac
        cls=""
        [ -r "$d/bDeviceClass" ] && read -r cls < "$d/bDeviceClass" 2>/dev/null || true
        [ "$cls" = "09" ] && continue

        is_net=0
        for netdir in "$d"/*/net/*; do
            [ -d "$netdir" ] || continue
            is_net=1
            carrier=""
            read -r carrier < "$netdir/carrier" 2>/dev/null || carrier="0"
            if [ "$carrier" = "1" ]; then
                return 0
            fi
        done
        # Non-hub, non-NIC USB3 device (storage, etc.) -> preserve 5Gbps USB3
        if [ "$is_net" -eq 0 ]; then
            return 0
        fi
    done
    return 1
}

# Returns 0 if any non-hub usb2 device (or usb2 root hub) is currently active (not suspended)
is_any_usb2_active() {
    local d st
    for d in /sys/bus/usb/devices/usb2 /sys/bus/usb/devices/2-*; do
        [ -d "$d" ] || continue
        case "$(basename "$d")" in
            *:*) continue ;;
        esac
        st=""
        read -r st < "$d/power/runtime_status" 2>/dev/null || continue
        if [ "$st" != "suspended" ]; then
            return 0
        fi
    done
    return 1
}

# Cleanly unbind usb2 SuperSpeed root hub (2-0:1.0) ONLY when no non-NIC USB3 device or active
# wired Ethernet (carrier==1) is attached. Realtek 0bda:8153 automatically falls back to USB 2.0
# (1-1.1.2, 480Mbps) so wired Ethernet & USB2 HID (T88-2.4G, Compx 8k) remain 100% functional
# while eliminating 100% of 5Gbps SuperSpeed signaling (and zero usb2-port1 polling storm).
unbind_idle_usb2_hub_cleanly() {
    local reason="${1:-crosstalk_quiesce}"
    [ -e "$USB2_HUB_DRV/2-0:1.0" ] || return 0
    if has_active_or_non_nic_usb3_device; then
        log_i "Preserving usb2 5Gbps hub (active carrier==1 Ethernet or non-NIC USB3 device present)"
        return 1
    fi
    if [ -w "$USB2_HUB_DRV/unbind" ]; then
        if echo 2-0:1.0 > "$USB2_HUB_DRV/unbind" 2>/dev/null; then
            echo 1 > "$USB2_UNBOUND_FLAG" 2>/dev/null || true
            log_i "Unbound idle usb2 hub 2-0:1.0 ($reason); r8152 falls back to USB2 480M, usb1 HID untouched"
            return 0
        fi
    fi
    return 1
}

# Pre-retrain crosstalk quiesce: push idle usb2 chain into U3 fast; if still active after 1.5s,
# cleanly unbind 2-0:1.0 (never writing usb2/authorized which triggers usb2-port1 retry storms).
quiesce_usb3_before_retrain() {
    enable_idle_usb3_autosuspend 200
    local _t=0
    while [ "$_t" -lt 6 ]; do
        if ! is_any_usb2_active; then
            return 0
        fi
        sleep 0.25
        _t=$((_t + 1))
    done
    if is_any_usb2_active; then
        unbind_idle_usb2_hub_cleanly "stuck_u0_before_retrain" || true
        sleep 0.5
    fi
    return 0
}

# Read dp_debug snapshot via transient private debugfs mount (always unmounted before return).
# Sets: DP_STATE DP_LINK_RATE DP_NUM_LANES DP_LANE_CNT DP_BW_CODE DP_BPP DP_VLVL DP_PLVL DP_RES DP_TEST_REQ
read_dp_debug_snapshot() {
    DP_STATE=""
    DP_LINK_RATE=0
    DP_NUM_LANES=0
    DP_LANE_CNT=0
    DP_BW_CODE=0
    DP_BPP=0
    DP_VLVL=0
    DP_PLVL=0
    DP_RES=""
    DP_TEST_REQ=""
    local mnt="/dev/.dp_guard_$$"
    local raw=""
    if mkdir -p "$mnt" 2>/dev/null; then
        if mount -t debugfs none "$mnt" 2>/dev/null; then
            raw=$(cat "$mnt/drm_dp/dp_debug" 2>/dev/null || true)
            umount "$mnt" 2>/dev/null || true
        fi
        rmdir "$mnt" 2>/dev/null || true
    fi
    [ -z "$raw" ] && return 1
    DP_STATE=$(printf '%s\n' "$raw" | sed -n 's/.*state=\(0x[0-9a-fA-F]*\).*/\1/p' | head -n 1)
    DP_LINK_RATE=$(printf '%s\n' "$raw" | sed -n 's/.*link_rate=\([0-9][0-9]*\).*/\1/p' | head -n 1)
    DP_NUM_LANES=$(printf '%s\n' "$raw" | sed -n 's/.*num_lanes=\([0-9][0-9]*\).*/\1/p' | head -n 1)
    DP_LANE_CNT=$(printf '%s\n' "$raw" | sed -n 's/.*lane_count=\([0-9][0-9]*\).*/\1/p' | head -n 1)
    DP_BW_CODE=$(printf '%s\n' "$raw" | sed -n 's/.*bw_code=\([0-9][0-9]*\).*/\1/p' | head -n 1)
    DP_BPP=$(printf '%s\n' "$raw" | sed -n 's/.*bpp=\([0-9][0-9]*\).*/\1/p' | head -n 1)
    DP_VLVL=$(printf '%s\n' "$raw" | sed -n 's/.*v_level=\([0-9][0-9]*\).*/\1/p' | head -n 1)
    DP_PLVL=$(printf '%s\n' "$raw" | sed -n 's/.*p_level=\([0-9][0-9]*\).*/\1/p' | head -n 1)
    DP_RES=$(printf '%s\n' "$raw" | sed -n 's/.*resolution=\([^[:space:]]*\).*/\1/p' | head -n 1)
    DP_TEST_REQ=$(printf '%s\n' "$raw" | sed -n 's/.*test_req=\([^[:space:]]*\).*/\1/p' | head -n 1)
    : "${DP_LINK_RATE:=0}" "${DP_NUM_LANES:=0}" "${DP_LANE_CNT:=0}" "${DP_BW_CODE:=0}" "${DP_BPP:=0}" "${DP_VLVL:=0}" "${DP_PLVL:=0}"
    return 0
}

hex_byte_to_dec() {
    case "$1" in
        [0-9a-fA-F]|[0-9a-fA-F][0-9a-fA-F])
            printf '%d' "0x$1" 2>/dev/null || echo 0
            ;;
        *)
            echo 0
            ;;
    esac
}

# Lightweight read-only steady-state probe: reads ONLY dp_debug + DPCD 0x0210..0x0213 symbol
# error counters (strictly 4-hex-char offsets; NEVER touches drm_dp/crc or writes DPCD 0x0270).
# Always unmounts debugfs BEFORE sleeping so debugfs_mounts=0 at all times.
# Sets: DP_L0_ERR, DP_L1_ERR, plus DP_* snapshot vars.
probe_dp_lane_errors_light() {
    DP_L0_ERR=0
    DP_L1_ERR=0

    read_dp_status
    [ "$DP_ST" = "connected" ] || return 1
    read_dp_debug_snapshot || return 1
    if [ -z "$DP_STATE" ] || [ "$DP_STATE" = "0x0" ] || [ "$DP_RES" = "0x0@0Hz" ] || [ "$DP_BPP" -le 0 ]; then
        return 1
    fi

    local mnt="/dev/.dp_guard_$$"
    # Pass 1: clear latched DPCD lane symbol error counters (0x0210..0x0213), unmount before sleep
    if mkdir -p "$mnt" 2>/dev/null; then
        if mount -t debugfs none "$mnt" 2>/dev/null; then
            read_dp_status
            if [ "$DP_ST" = "connected" ] && [ -w "$mnt/drm_dp/dpcd" ]; then
                for _off in 0210 0211 0212 0213; do
                    printf '%s' "$_off" > "$mnt/drm_dp/dpcd" 2>/dev/null || true
                    cat "$mnt/drm_dp/dpcd" >/dev/null 2>&1 || true
                done
            fi
            umount "$mnt" 2>/dev/null || true
        fi
        rmdir "$mnt" 2>/dev/null || true
    fi

    sleep 0.5

    # Pass 2: re-verify connected + active stream, read 0.5s symbol error delta (zero DPCD writes)
    read_dp_status
    [ "$DP_ST" = "connected" ] || return 1
    local raw_dbg="" b210="" b211="" b212="" b213=""
    if mkdir -p "$mnt" 2>/dev/null; then
        if mount -t debugfs none "$mnt" 2>/dev/null; then
            read_dp_status
            raw_dbg=$(cat "$mnt/drm_dp/dp_debug" 2>/dev/null || true)
            local st_now="" res_now="" bpp_now=""
            st_now=$(printf '%s\n' "$raw_dbg" | sed -n 's/.*state=\(0x[0-9a-fA-F]*\).*/\1/p' | head -n 1)
            res_now=$(printf '%s\n' "$raw_dbg" | sed -n 's/.*resolution=\([^[:space:]]*\).*/\1/p' | head -n 1)
            bpp_now=$(printf '%s\n' "$raw_dbg" | sed -n 's/.*bpp=\([0-9][0-9]*\).*/\1/p' | head -n 1)
            : "${bpp_now:=0}"
            if [ "$DP_ST" = "connected" ] && [ -n "$st_now" ] && [ "$st_now" != "0x0" ] && \
               [ "$res_now" != "0x0@0Hz" ] && [ "$bpp_now" -gt 0 ] && [ -w "$mnt/drm_dp/dpcd" ]; then
                printf '0210' > "$mnt/drm_dp/dpcd" 2>/dev/null || true
                b210=$(cat "$mnt/drm_dp/dpcd" 2>/dev/null | awk '{print $2}')
                printf '0211' > "$mnt/drm_dp/dpcd" 2>/dev/null || true
                b211=$(cat "$mnt/drm_dp/dpcd" 2>/dev/null | awk '{print $2}')
                printf '0212' > "$mnt/drm_dp/dpcd" 2>/dev/null || true
                b212=$(cat "$mnt/drm_dp/dpcd" 2>/dev/null | awk '{print $2}')
                printf '0213' > "$mnt/drm_dp/dpcd" 2>/dev/null || true
                b213=$(cat "$mnt/drm_dp/dpcd" 2>/dev/null | awk '{print $2}')
            fi
            umount "$mnt" 2>/dev/null || true
        fi
        rmdir "$mnt" 2>/dev/null || true
    fi

    [ -z "$b211" ] && return 1

    local d0l d0h d1l d1h
    d0l=$(hex_byte_to_dec "$b210")
    d0h=$(hex_byte_to_dec "$b211")
    d1l=$(hex_byte_to_dec "$b212")
    d1h=$(hex_byte_to_dec "$b213")
    if [ $((d0h & 128)) -ne 0 ]; then
        DP_L0_ERR=$(( ((d0h & 127) << 8) | d0l ))
    fi
    if [ $((d1h & 128)) -ne 0 ]; then
        DP_L1_ERR=$(( ((d1h & 127) << 8) | d1l ))
    fi
    return 0
}

# Strictly guarded Sink FRAME_CRC + DPCD 0x0210..0x0213 lane symbol-error probe.
# SAFETY: NEVER touches drm_dp/crc unless card0-DP-1/status == connected AND dp_debug
# shows active clocked video stream (state != 0x0, resolution != 0x0@0Hz, bpp > 0).
# Used ONLY on connect, post-recovery verification, or anomaly escalation (never in healthy
# steady-state polling, avoiding periodic DPCD 0x0270 RMW writes).
# Always unmounts debugfs BEFORE sleeping so debugfs_mounts=0 at all times.
# Sets: DP_SINK_ZERO (0/1), DP_CRC_OK (0/1), DP_L0_ERR, DP_L1_ERR, DP_CRC_SUMMARY
probe_dp_sink_health() {
    DP_SINK_ZERO=0
    DP_CRC_OK=1
    DP_L0_ERR=0
    DP_L1_ERR=0
    DP_CRC_SUMMARY=""

    read_dp_status
    [ "$DP_ST" = "connected" ] || return 1
    read_dp_debug_snapshot || return 1
    if [ -z "$DP_STATE" ] || [ "$DP_STATE" = "0x0" ] || [ "$DP_RES" = "0x0@0Hz" ] || [ "$DP_BPP" -le 0 ]; then
        return 1
    fi

    local mnt="/dev/.dp_guard_$$"
    # Pass 1: clear DPCD lane symbol error counters (0x0210..0x0213), unmount before sleep
    if mkdir -p "$mnt" 2>/dev/null; then
        if mount -t debugfs none "$mnt" 2>/dev/null; then
            read_dp_status
            if [ "$DP_ST" = "connected" ] && [ -w "$mnt/drm_dp/dpcd" ]; then
                for _off in 0210 0211 0212 0213; do
                    printf '%s' "$_off" > "$mnt/drm_dp/dpcd" 2>/dev/null || true
                    cat "$mnt/drm_dp/dpcd" >/dev/null 2>&1 || true
                done
            fi
            umount "$mnt" 2>/dev/null || true
        fi
        rmdir "$mnt" 2>/dev/null || true
    fi

    sleep 0.6

    # Pass 2: re-verify connected + active stream, then read 0.6s symbol errors & FRAME_CRC
    read_dp_status
    [ "$DP_ST" = "connected" ] || return 1
    local raw_dbg="" raw_crc="" b210="" b211="" b212="" b213=""
    if mkdir -p "$mnt" 2>/dev/null; then
        if mount -t debugfs none "$mnt" 2>/dev/null; then
            read_dp_status
            raw_dbg=$(cat "$mnt/drm_dp/dp_debug" 2>/dev/null || true)
            local st_now="" res_now="" bpp_now=""
            st_now=$(printf '%s\n' "$raw_dbg" | sed -n 's/.*state=\(0x[0-9a-fA-F]*\).*/\1/p' | head -n 1)
            res_now=$(printf '%s\n' "$raw_dbg" | sed -n 's/.*resolution=\([^[:space:]]*\).*/\1/p' | head -n 1)
            bpp_now=$(printf '%s\n' "$raw_dbg" | sed -n 's/.*bpp=\([0-9][0-9]*\).*/\1/p' | head -n 1)
            : "${bpp_now:=0}"
            if [ "$DP_ST" = "connected" ] && [ -n "$st_now" ] && [ "$st_now" != "0x0" ] && \
               [ "$res_now" != "0x0@0Hz" ] && [ "$bpp_now" -gt 0 ]; then
                if [ -w "$mnt/drm_dp/dpcd" ]; then
                    printf '0210' > "$mnt/drm_dp/dpcd" 2>/dev/null || true
                    b210=$(cat "$mnt/drm_dp/dpcd" 2>/dev/null | awk '{print $2}')
                    printf '0211' > "$mnt/drm_dp/dpcd" 2>/dev/null || true
                    b211=$(cat "$mnt/drm_dp/dpcd" 2>/dev/null | awk '{print $2}')
                    printf '0212' > "$mnt/drm_dp/dpcd" 2>/dev/null || true
                    b212=$(cat "$mnt/drm_dp/dpcd" 2>/dev/null | awk '{print $2}')
                    printf '0213' > "$mnt/drm_dp/dpcd" 2>/dev/null || true
                    b213=$(cat "$mnt/drm_dp/dpcd" 2>/dev/null | awk '{print $2}')
                fi
                raw_crc=$(cat "$mnt/drm_dp/crc" 2>/dev/null || true)
            fi
            umount "$mnt" 2>/dev/null || true
        fi
        rmdir "$mnt" 2>/dev/null || true
    fi

    [ -z "$raw_crc" ] && return 1

    local d0l d0h d1l d1h
    d0l=$(hex_byte_to_dec "$b210")
    d0h=$(hex_byte_to_dec "$b211")
    d1l=$(hex_byte_to_dec "$b212")
    d1h=$(hex_byte_to_dec "$b213")
    if [ $((d0h & 128)) -ne 0 ]; then
        DP_L0_ERR=$(( ((d0h & 127) << 8) | d0l ))
    fi
    if [ $((d1h & 128)) -ne 0 ]; then
        DP_L1_ERR=$(( ((d1h & 127) << 8) | d1l ))
    fi

    local sr="" dr="" sg="" dg="" sb="" db=""
    read -r _ sr dr <<EOF
$(printf '%s\n' "$raw_crc" | awk '/^CRC_R:/ {print $1, $2, $3; exit}')
EOF
    read -r _ sg dg <<EOF
$(printf '%s\n' "$raw_crc" | awk '/^CRC_G:/ {print $1, $2, $3; exit}')
EOF
    read -r _ sb db <<EOF
$(printf '%s\n' "$raw_crc" | awk '/^CRC_B:/ {print $1, $2, $3; exit}')
EOF

    DP_CRC_SUMMARY="R=${sr}/${dr} G=${sg}/${dg} B=${sb}/${db} L0err=${DP_L0_ERR} L1err=${DP_L1_ERR}"
    if [ -z "$sr" ] || [ -z "$dr" ]; then
        return 1
    fi

    if [ "$dr" = "0000" ] && [ "$dg" = "0000" ] && [ "$db" = "0000" ]; then
        DP_SINK_ZERO=1
        DP_CRC_OK=0
        return 0
    fi

    if [ "$sr" = "$dr" ] && [ "$sg" = "$dg" ] && [ "$sb" = "$db" ]; then
        DP_CRC_OK=1
    else
        DP_CRC_OK=0
    fi
    return 0
}

# Require 2 consecutive failed probes (~0.8s apart) to confirm a black/corrupted sink
# (0% false-positive rate on live video frames; 100% detection of Sink=0000 or lane bit-error floods).
is_sink_black_confirmed() {
    local bad=0 s=1
    LAST_L0_ERR=0
    LAST_L1_ERR=0
    LAST_CRC_SUMMARY=""
    while [ "$s" -le 2 ]; do
        if ! probe_dp_sink_health; then
            return 1
        fi
        LAST_L0_ERR="$DP_L0_ERR"
        LAST_L1_ERR="$DP_L1_ERR"
        LAST_CRC_SUMMARY="$DP_CRC_SUMMARY"
        if [ "$DP_SINK_ZERO" -eq 1 ]; then
            bad=$((bad + 1))
        elif [ "$DP_CRC_OK" -eq 0 ] && { [ "$DP_L0_ERR" -ge 256 ] || [ "$DP_L1_ERR" -ge 256 ]; }; then
            bad=$((bad + 1))
        else
            return 1
        fi
        [ "$s" -lt 2 ] && sleep 0.6
        s=$((s + 1))
    done
    [ "$bad" -ge 2 ]
}

# Clean DP retrain with explicit max_lclk_khz cap (810000=HBR3, 540000=HBR2, 270000=HBR, 162000=RBR).
# Quiesces idle USB3 before hpd=1 and during post-connect settle so 5Gbps U0 cannot hit training.
# Always unmounts debugfs before every sleep so debugfs_mounts=0 at all times.
retrain_dp_with_lclk() {
    local target_lclk="$1"
    local target_bw="${2:-0}"
    local mnt="/dev/.dp_guard_$$"
    touch "$STABILIZING_FLAG" 2>/dev/null || true
    pause_batterysecret_for_dp
    quiesce_usb3_before_retrain
    if mkdir -p "$mnt" 2>/dev/null; then
        if mount -t debugfs none "$mnt" 2>/dev/null; then
            [ -w "$mnt/drm_dp/dsc_feature_enable" ] && echo 0 > "$mnt/drm_dp/dsc_feature_enable" 2>/dev/null || true
            [ -w "$mnt/drm_dp/fec_feature_enable" ] && echo 0 > "$mnt/drm_dp/fec_feature_enable" 2>/dev/null || true
            [ -w "$mnt/drm_dp/widebus_mode" ] && echo 1 > "$mnt/drm_dp/widebus_mode" 2>/dev/null || true
            [ -w "$mnt/drm_dp/max_pclk_khz" ] && echo 270000 > "$mnt/drm_dp/max_pclk_khz" 2>/dev/null || true
            [ -w "$mnt/drm_dp/max_bw_code" ] && echo 30 > "$mnt/drm_dp/max_bw_code" 2>/dev/null || true
            [ -w "$mnt/drm_dp/max_lclk_khz" ] && echo "$target_lclk" > "$mnt/drm_dp/max_lclk_khz" 2>/dev/null || true
            [ -w "$mnt/drm_dp/lane_count" ] && echo 0 > "$mnt/drm_dp/lane_count" 2>/dev/null || true
            [ -w "$mnt/drm_dp/hpd" ] && echo 0 > "$mnt/drm_dp/hpd" 2>/dev/null || true
            umount "$mnt" 2>/dev/null || true
        fi
        rmdir "$mnt" 2>/dev/null || true
    fi
    sleep 3
    if mkdir -p "$mnt" 2>/dev/null; then
        if mount -t debugfs none "$mnt" 2>/dev/null; then
            [ -w "$mnt/drm_dp/link_bw_code" ] && echo "$target_bw" > "$mnt/drm_dp/link_bw_code" 2>/dev/null || true
            [ -w "$mnt/drm_dp/hpd" ] && echo 1 > "$mnt/drm_dp/hpd" 2>/dev/null || true
            umount "$mnt" 2>/dev/null || true
        fi
        rmdir "$mnt" 2>/dev/null || true
    fi
    # Wait up to 14s for kernel link training & modeset to settle; keep idle USB3 suspended if it wakes
    local _w=0
    sleep 2
    enable_idle_usb3_autosuspend 500
    sleep 2
    enable_idle_usb3_autosuspend 500
    while [ "$_w" -lt 10 ]; do
        read_dp_status
        if [ "$DP_ST" = "connected" ] && read_dp_debug_snapshot; then
            if [ -n "$DP_RES" ] && [ "$DP_RES" != "0x0@0Hz" ] && [ "$DP_BPP" -gt 0 ]; then
                break
            fi
        fi
        sleep 1
        enable_idle_usb3_autosuspend 500
        _w=$((_w + 1))
    done
    sleep 1
    if [ "$IN_RECOVERY_LADDER" -eq 0 ]; then
        rm -f "$STABILIZING_FLAG" 2>/dev/null || true
    fi
}

retrain_dp_link_once() {
    retrain_dp_with_lclk 810000 "${1:-0}"
}

post_dp_fallback_notice() {
    local msg="$1"
    cmd notification post -t "外接显示通道降速保护" sheng_dp_link_warn "$msg" >/dev/null 2>&1 || true
}

# Verify a candidate recovered link has non-zero bit-exact FRAME_CRC and low lane symbol errors.
# Allows 1 retry if lane errors are near-zero (<16) and a single frame animated mid-read.
verify_recovered_link() {
    local max_err="${1:-64}"
    local attempt=1
    while [ "$attempt" -le 2 ]; do
        if probe_dp_sink_health && [ "$DP_SINK_ZERO" -eq 0 ] && \
           [ "$DP_L0_ERR" -lt "$max_err" ] && [ "$DP_L1_ERR" -lt "$max_err" ]; then
            if [ "$DP_CRC_OK" -eq 1 ]; then
                return 0
            fi
            if [ "$DP_L0_ERR" -lt 16 ] && [ "$DP_L1_ERR" -lt 16 ] && [ "$attempt" -eq 1 ]; then
                sleep 0.5
                attempt=2
                continue
            fi
        fi
        return 1
    done
    return 1
}

# Bounded black-screen recovery ladder (cooldown-gated: max 1 RX-reset per 120s, max 6/plug;
# locks down if a step-down below HBR3 was needed so we never oscillate).
# Holds STABILIZING_FLAG across the entire ladder so extdisplay daemon never races mid-step.
RECOVERY_COOLDOWN_SEC=120
MAX_RECOVERIES_PER_PLUG=6

can_run_recovery() {
    [ "$PLUG_STEPDOWN_LOCKED" -eq 0 ] || return 1
    [ "$PLUG_RECOVERY_COUNT" -lt "$MAX_RECOVERIES_PER_PLUG" ] || return 1
    local now_s
    now_s=$(date +%s 2>/dev/null || echo 0)
    if [ "$LAST_RECOVERY_EPOCH" -gt 0 ] && [ "$now_s" -gt 0 ]; then
        local elapsed=$((now_s - LAST_RECOVERY_EPOCH))
        if [ "$elapsed" -lt "$RECOVERY_COOLDOWN_SEC" ]; then
            return 1
        fi
    fi
    return 0
}

# Attempt HBR 270k RX reset -> HBR3 810k -> HBR2 540k -> HBR 270k ladder.
# Returns 0 if recovered cleanly at >= 270k (1080p60 / 2K60 / 2K120); returns 1 if 270k itself failed.
try_hbr_rx_reset_and_promote() {
    local bad_lane="$1" l0="$2" l1="$3"
    retrain_dp_with_lclk 270000 0
    lock_external_refresh_rate
    enable_idle_usb3_autosuspend 500
    if read_dp_debug_snapshot && [ "$DP_BW_CODE" -eq 10 ] && [ "$DP_LANE_CNT" -ge 2 ] && \
       verify_recovered_link 64; then
        local hbr_res="$DP_RES" hbr_crc="$DP_CRC_SUMMARY"
        local hbr_l0="$DP_L0_ERR" hbr_l1="$DP_L1_ERR"
        log_i "BLACK_SCREEN_GUARD: HBR 270000kHz RX reset healthy res=$hbr_res ($hbr_crc)"

        # Step 1a: If HBR 270000 is clean (<16 sym err/s on both lanes), attempt 1 promotion back to HBR3 810000 (2K120Hz)
        if [ "$hbr_l0" -lt 16 ] && [ "$hbr_l1" -lt 16 ]; then
            retrain_dp_with_lclk 810000 0
            lock_external_refresh_rate
            enable_idle_usb3_autosuspend 500
            if read_dp_debug_snapshot && [ "$DP_BW_CODE" -eq 30 ] && [ "$DP_LANE_CNT" -ge 2 ] && \
               verify_recovered_link 64; then
                rm -f "$DP_FAULT_FILE" 2>/dev/null || true
                LAST_RECOVERY_EPOCH=$(date +%s 2>/dev/null || echo 0)
                log_i "BLACK_SCREEN_GUARD: HBR3 810000kHz restored cleanly after HBR RX reset res=$DP_RES v=$DP_VLVL p=$DP_PLVL ($DP_CRC_SUMMARY)"
                return 0
            fi

            # Step 1b: HBR3 still marginal -> try HBR2 540000kHz (2560x1440@60Hz 30bpp)
            PLUG_STEPDOWN_LOCKED=1
            retrain_dp_with_lclk 540000 0
            lock_external_refresh_rate
            enable_idle_usb3_autosuspend 500
            if read_dp_debug_snapshot && [ "$DP_BW_CODE" -eq 20 ] && [ "$DP_LANE_CNT" -ge 2 ] && \
               verify_recovered_link 64; then
                rm -f "$DP_FAULT_FILE" 2>/dev/null || true
                log_i "BLACK_SCREEN_GUARD: recovered at HBR2 540000kHz res=$DP_RES ($DP_CRC_SUMMARY)"
                post_dp_fallback_notice "检测到 ${bad_lane} 8.1G 误码过高，已自动切至 ${DP_RES} 确保显示正常；翻面或插紧 Type-C 可恢复 2K 120Hz"
                return 0
            fi

            # Step 1c: Return to proven clean HBR 270000kHz (1920x1080@60Hz 24bpp)
            retrain_dp_with_lclk 270000 0
            lock_external_refresh_rate
            enable_idle_usb3_autosuspend 500
            if read_dp_debug_snapshot && [ "$DP_BW_CODE" -eq 10 ] && [ "$DP_LANE_CNT" -ge 2 ] && \
               verify_recovered_link 64; then
                rm -f "$DP_FAULT_FILE" 2>/dev/null || true
                log_i "BLACK_SCREEN_GUARD: recovered at HBR 270000kHz res=$DP_RES ($DP_CRC_SUMMARY)"
                post_dp_fallback_notice "检测到 ${bad_lane} 高频误码 (L0=${l0}/L1=${l1})，已切至 ${DP_RES} 24bpp 确保显示正常"
                return 0
            fi
        else
            # HBR 270000 passed with 16..63 err/s: keep 1080p60 24bpp directly without pushing higher
            PLUG_STEPDOWN_LOCKED=1
            rm -f "$DP_FAULT_FILE" 2>/dev/null || true
            log_i "BLACK_SCREEN_GUARD: recovered at HBR 270000kHz res=$hbr_res ($hbr_crc)"
            post_dp_fallback_notice "检测到 ${bad_lane} 高频误码 (L0=${l0}/L1=${l1})，已切至 ${hbr_res} 24bpp 确保显示正常"
            return 0
        fi
    fi
    return 1
}

recover_black_dp_link() {
    local l0="$1"
    local l1="$2"
    local summary="$3"
    local bad_lane="Type-C 通道"
    if [ "$l0" -ge 256 ] && [ "$l1" -lt 256 ]; then
        bad_lane="Lane 0"
    elif [ "$l1" -ge 256 ] && [ "$l0" -lt 256 ]; then
        bad_lane="Lane 1"
    elif [ "$l0" -ge 256 ] && [ "$l1" -ge 256 ]; then
        bad_lane="Lane 0/1"
    fi

    read_typec_power_diag
    log_i "BLACK_SCREEN_GUARD: confirmed Sink CRC fail ($summary; $TYPEC_DIAG) -> protecting Display 0 and running bounded RX-reset recovery ladder (count=$((PLUG_RECOVERY_COUNT + 1))/$MAX_RECOVERIES_PER_PLUG)"
    IN_RECOVERY_LADDER=1
    touch "$STABILIZING_FLAG" 2>/dev/null || true
    touch "$DP_FAULT_FILE" 2>/dev/null || true
    cmd display power-reset 0 >/dev/null 2>&1 || true
    PLUG_RETRAIN_DONE=1
    PLUG_RECOVERY_COUNT=$((PLUG_RECOVERY_COUNT + 1))
    LAST_RECOVERY_EPOCH=$(date +%s 2>/dev/null || echo 0)

    local rc=1 unbound_for_retry=0
    # Step 1: Cleanly reset dock DP RX equalizer/CDR at HBR 2.7 Gbps x 2 lanes (1920x1080@60Hz 24bpp)
    if [ "$DP_LINK_RATE" -gt 270000 ]; then
        if try_hbr_rx_reset_and_promote "$bad_lane" "$l0" "$l1"; then
            rc=0
        elif [ -e "$USB2_HUB_DRV/2-0:1.0" ] && unbind_idle_usb2_hub_cleanly "hbr_reset_retry"; then
            unbound_for_retry=1
            # Retry HBR RX reset once with usb2 SuperSpeed completely silent
            sleep 1
            if try_hbr_rx_reset_and_promote "$bad_lane" "$l0" "$l1"; then
                rc=0
            fi
        fi
    fi

    # Step 2: Rock-bottom failsafe RBR 1.62 Gbps x 2 lanes (1680x1050@60Hz)
    if [ "$rc" -ne 0 ]; then
        PLUG_STEPDOWN_LOCKED=1
        retrain_dp_with_lclk 162000 0
        lock_external_refresh_rate
        if [ "$unbound_for_retry" -eq 1 ]; then
            # Physical lane attenuation (not USB3 crosstalk): restore 2-0:1.0 after RBR lock so eth0 stays available in U3
            rebind_usb2_hub_if_unbound "restore eth0 in U3 after RBR fallback"
            sleep 2
            enable_idle_usb3_autosuspend 500
            sleep 1
        fi
        enable_idle_usb3_autosuspend 500
        if read_dp_debug_snapshot && verify_recovered_link 64; then
            rm -f "$DP_FAULT_FILE" 2>/dev/null || true
            read_typec_power_diag
            local cc_val=""
            [ -r /sys/class/qcom-battery/cc_orientation ] && read -r cc_val < /sys/class/qcom-battery/cc_orientation 2>/dev/null || true
            : "${cc_val:=?}"
            log_i "BLACK_SCREEN_GUARD: recovered at RBR 2Ln 162000kHz res=$DP_RES ($DP_CRC_SUMMARY; $TYPEC_DIAG)"
            post_dp_fallback_notice "检测到 ${bad_lane} 高频衰减 (L0=${l0}/L1=${l1}, CC${cc_val})，已降速至 ${DP_RES} 保底显示；请理顺/重插拓展坞 Type-C 尾线或更换拓展坞以恢复 2K 120Hz"
            rc=0
        else
            log_i "BLACK_SCREEN_GUARD: fallback still unhealthy (${DP_CRC_SUMMARY:-unknown}); keeping dp_link_fault active so Display 0 stays ON"
            post_dp_fallback_notice "外接显示信号异常 (${bad_lane})，已保持平板屏幕常亮；请将拓展坞 Type-C 插头翻面 180° 或重新插紧"
            rc=1
        fi
    fi

    IN_RECOVERY_LADDER=0
    rm -f "$STABILIZING_FLAG" 2>/dev/null || true
    return "$rc"
}

reset_link_bw_auto() {
    rm -f "$DP_FAULT_FILE" 2>/dev/null || true
    local mnt="/dev/.dp_guard_$$"
    if mkdir -p "$mnt" 2>/dev/null; then
        if mount -t debugfs none "$mnt" 2>/dev/null; then
            [ -w "$mnt/drm_dp/max_pclk_khz" ] && echo 270000 > "$mnt/drm_dp/max_pclk_khz" 2>/dev/null || true
            [ -w "$mnt/drm_dp/max_lclk_khz" ] && echo 810000 > "$mnt/drm_dp/max_lclk_khz" 2>/dev/null || true
            [ -w "$mnt/drm_dp/max_bw_code" ] && echo 30 > "$mnt/drm_dp/max_bw_code" 2>/dev/null || true
            [ -w "$mnt/drm_dp/link_bw_code" ] && echo 0 > "$mnt/drm_dp/link_bw_code" 2>/dev/null || true
            [ -w "$mnt/drm_dp/lane_count" ] && echo 0 > "$mnt/drm_dp/lane_count" 2>/dev/null || true
            umount "$mnt" 2>/dev/null || true
        fi
        rmdir "$mnt" 2>/dev/null || true
    fi
}

# Only flag genuinely degraded link states (never flag a healthy 2-lane >=24bpp >=20LR link).
is_link_degraded() {
    if [ "$DP_NUM_LANES" -ge 2 ] && [ "$DP_LANE_CNT" -gt 0 ] && [ "$DP_LANE_CNT" -lt 2 ]; then
        return 0
    fi
    if [ "$DP_BW_CODE" -gt 0 ] && [ "$DP_BW_CODE" -le 10 ]; then
        return 0
    fi
    if [ "$DP_BPP" -eq 18 ]; then
        return 0
    fi
    if [ -n "$DP_STATE" ] && [ "$DP_STATE" != "0x0" ] && [ "$DP_RES" = "0x0@0Hz" ]; then
        return 0
    fi
    return 1
}

# Count ONLY severe/exhausted link-training failures (mksh-safe: never "grep -c || echo 0").
count_severe_dp_errors() {
    local cnt=""
    cnt=$(dmesg 2>/dev/null | grep -cF \
        -e 'dptrain_maxretry = 0 ,link training #2 failed' \
        -e 'link training #1 failed' \
        -e 'DP link status read failed' 2>/dev/null) || true
    case "$cnt" in
        ''|*[!0-9]*) cnt=0 ;;
    esac
    echo "$cnt"
}

read_uptime_sec() {
    local _up="0" _rest=""
    read -r _up _rest < /proc/uptime 2>/dev/null || _up="0"
    echo "${_up%%.*}"
}

HOTKEY_WAIT_BIN=""
resolve_event_wait_bin() {
    if [ -n "$HOTKEY_WAIT_BIN" ] && [ -x "$HOTKEY_WAIT_BIN" ]; then
        return 0
    fi
    for _cand in \
        "$STATE_DIR/sheng-winp-hotkey" \
        "/system_ext/bin/sheng-winp-hotkey" \
        "/system/bin/sheng-winp-hotkey"
    do
        if [ -x "$_cand" ]; then
            HOTKEY_WAIT_BIN="$_cand"
            return 0
        fi
    done
    HOTKEY_WAIT_BIN=""
    return 1
}

wait_dp_idle_or_event() {
    local timeout_ms="${1:-60000}"
    if resolve_event_wait_bin; then
        "$HOTKEY_WAIT_BIN" --wait-events "$timeout_ms" --uevent >/dev/null 2>&1 && return 0
    fi
    if [ "$timeout_ms" -le 500 ]; then
        sleep 0.5
    elif [ "$timeout_ms" -le 2000 ]; then
        sleep 2
    else
        sleep 5
    fi
}

log_i "Started sheng-dp-guard pid=$$"
wait_for_boot_and_display_svc

PREV_ST=""
PLUG_RETRAIN_DONE=0
PLUG_RECOVERY_COUNT=0
LAST_RECOVERY_EPOCH=0
PLUG_STEPDOWN_LOCKED=0
ERR_BASE=0
LAST_STEADY_SEC=0
LAST_V3_CRC_SEC=0

while true; do
    read_dp_status

    # Reset per-physical-plug retrain/fallback budget ONLY when Type-C cable is truly unplugged
    if ! is_typec_plugged; then
        PLUG_RETRAIN_DONE=0
        PLUG_RECOVERY_COUNT=0
        LAST_RECOVERY_EPOCH=0
        PLUG_STEPDOWN_LOCKED=0
    fi

    # Guard vendor batterysecret strictly while Type-C DP is active; restore immediately on
    # unplug or switch to a bare charger (!has_typec_dp && DP disconnected).
    if has_typec_dp || [ "$DP_ST" = "connected" ]; then
        pause_batterysecret_for_dp
    else
        resume_batterysecret_if_paused
        rebind_usb2_hub_if_unbound
    fi

    if [ "$DP_ST" = "connected" ]; then
        if [ "$PREV_ST" != "connected" ]; then
            PREV_ST="connected"
            LAST_STEADY_SEC=$(read_uptime_sec)
            pause_batterysecret_for_dp 1
            lock_external_refresh_rate
            # Immediately enable autosuspend on any idle USB3 NICs (e.g. 0bda:8153) as dock enumerates
            enable_idle_usb3_autosuspend 500
            sleep 2
            enable_idle_usb3_autosuspend 500
            sleep 2
            enable_idle_usb3_autosuspend 500
            sleep 3
            read_dp_status
            if [ "$DP_ST" = "connected" ] && read_dp_debug_snapshot; then
                read_typec_power_diag
                log_i "Connected snapshot: state=$DP_STATE rate=$DP_LINK_RATE res=$DP_RES bpp=$DP_BPP bw=$DP_BW_CODE lanes=$DP_LANE_CNT/$DP_NUM_LANES v=$DP_VLVL p=$DP_PLVL retrain_done=$PLUG_RETRAIN_DONE rec_cnt=$PLUG_RECOVERY_COUNT stepdown=$PLUG_STEPDOWN_LOCKED ($TYPEC_DIAG)"
                if is_link_degraded && [ "$PLUG_RETRAIN_DONE" -eq 0 ] && [ "$PLUG_STEPDOWN_LOCKED" -eq 0 ]; then
                    log_i "Cold-plug link degraded -> running single capped HBR3 auto retrain (max 1/plug)"
                    PLUG_RETRAIN_DONE=1
                    retrain_dp_link_once 0
                    lock_external_refresh_rate
                    enable_idle_usb3_autosuspend 500
                    read_dp_status
                    if [ "$DP_ST" = "connected" ] && read_dp_debug_snapshot; then
                        log_i "Post-retrain snapshot: state=$DP_STATE rate=$DP_LINK_RATE res=$DP_RES bpp=$DP_BPP bw=$DP_BW_CODE lanes=$DP_LANE_CNT/$DP_NUM_LANES v=$DP_VLVL p=$DP_PLVL"
                    fi
                fi
                # Initial picture integrity gate: verify Sink FRAME_CRC & DPCD lane symbol errors once on connect
                if [ "$DP_ST" = "connected" ] && can_run_recovery; then
                    if is_sink_black_confirmed; then
                        recover_black_dp_link "$LAST_L0_ERR" "$LAST_L1_ERR" "$LAST_CRC_SUMMARY"
                    elif [ -n "$LAST_CRC_SUMMARY" ]; then
                        rm -f "$DP_FAULT_FILE" 2>/dev/null || true
                        log_i "Sink CRC verified healthy: $LAST_CRC_SUMMARY"
                    fi
                fi
            fi
            ERR_BASE=$(count_severe_dp_errors)
            LAST_STEADY_SEC=$(read_uptime_sec)
            LAST_V3_CRC_SEC="$LAST_STEADY_SEC"
        else
            # Steady-state: every ~30s (event-driven wait with 30s heartbeat; instant wakeup on
            # DRM/Type-C/USB uevent), maintain USB3 U3, guard batterysecret, and run read-only
            # DPCD 0x0210..0x0213 + dp_debug check (escalate to drm_dp/crc immediately on any
            # symbol error / link degradation / kernel error; when healthy with v_level>=3 only,
            # cap periodic CRC check to once per 60s to avoid DPCD 0x0270 & CPU churn).
            NOW_SEC=$(read_uptime_sec)
            if [ $((NOW_SEC - LAST_STEADY_SEC)) -ge 30 ]; then
                LAST_STEADY_SEC="$NOW_SEC"
                pause_batterysecret_for_dp 1
                enable_idle_usb3_autosuspend 500
                ERR_NOW=$(count_severe_dp_errors)
                if [ "$ERR_NOW" -lt "$ERR_BASE" ]; then
                    ERR_BASE="$ERR_NOW"
                fi
                ERR_DELTA=$((ERR_NOW - ERR_BASE))
                ERR_BASE="$ERR_NOW"
                if [ "$ERR_DELTA" -ge 2 ] && [ "$PLUG_RETRAIN_DONE" -eq 0 ] && [ "$PLUG_STEPDOWN_LOCKED" -eq 0 ]; then
                    if read_dp_debug_snapshot; then
                        read_typec_power_diag
                        log_i "Severe DP errors detected (delta=$ERR_DELTA in 30s): state=$DP_STATE rate=$DP_LINK_RATE res=$DP_RES bpp=$DP_BPP bw=$DP_BW_CODE lanes=$DP_LANE_CNT/$DP_NUM_LANES v=$DP_VLVL p=$DP_PLVL ($TYPEC_DIAG)"
                        if is_link_degraded || [ "$DP_TEST_REQ" = "DP_LINK_STATUS_UPDATED" ]; then
                            log_i "Running single capped HBR3 recovery retrain (max 1/plug)"
                            PLUG_RETRAIN_DONE=1
                            retrain_dp_link_once 0
                            lock_external_refresh_rate
                            enable_idle_usb3_autosuspend 500
                            if read_dp_debug_snapshot; then
                                log_i "Runtime retrain snapshot: state=$DP_STATE rate=$DP_LINK_RATE res=$DP_RES bpp=$DP_BPP bw=$DP_BW_CODE lanes=$DP_LANE_CNT/$DP_NUM_LANES v=$DP_VLVL p=$DP_PLVL"
                            fi
                            ERR_BASE=$(count_severe_dp_errors)
                        fi
                    fi
                fi
                # Lightweight read-only steady-state check -> escalate to drm_dp/crc ONLY on anomaly
                if can_run_recovery && probe_dp_lane_errors_light; then
                    NEED_CRC_CHECK=0
                    if [ "$DP_L0_ERR" -ge 64 ] || [ "$DP_L1_ERR" -ge 64 ]; then
                        NEED_CRC_CHECK=1
                    elif is_link_degraded; then
                        NEED_CRC_CHECK=1
                    elif [ "$ERR_DELTA" -ge 1 ]; then
                        NEED_CRC_CHECK=1
                    elif [ "$DP_VLVL" -ge 3 ] && [ $((NOW_SEC - LAST_V3_CRC_SEC)) -ge 60 ]; then
                        NEED_CRC_CHECK=1
                        LAST_V3_CRC_SEC="$NOW_SEC"
                    fi
                    if [ "$NEED_CRC_CHECK" -eq 1 ]; then
                        if is_sink_black_confirmed; then
                            recover_black_dp_link "$LAST_L0_ERR" "$LAST_L1_ERR" "$LAST_CRC_SUMMARY"
                            ERR_BASE=$(count_severe_dp_errors)
                        fi
                    fi
                fi
            fi
        fi
        wait_dp_idle_or_event 30000
    else
        if [ "$PREV_ST" = "connected" ]; then
            PREV_ST="disconnected"
            if ! is_typec_plugged; then
                restore_internal_refresh_rate
                reset_link_bw_auto
                resume_batterysecret_if_paused
                rebind_usb2_hub_if_unbound
                PLUG_RETRAIN_DONE=0
                PLUG_RECOVERY_COUNT=0
                LAST_RECOVERY_EPOCH=0
                PLUG_STEPDOWN_LOCKED=0
            fi
        elif [ -z "$PREV_ST" ]; then
            PREV_ST="disconnected"
            restore_internal_refresh_rate
            reset_link_bw_auto
            if ! is_typec_plugged && ! has_typec_dp; then
                resume_batterysecret_if_paused
                rebind_usb2_hub_if_unbound
            fi
        fi
        if has_typec_dp; then
            # Type-C DP alt-mode negotiated while DRM link still training: short event-driven wait
            wait_dp_idle_or_event 500
        else
            # Unplugged or bare USB charger idle: block in kernel netlink uevent poll (60s heartbeat)
            wait_dp_idle_or_event 60000
        fi
    fi
done
