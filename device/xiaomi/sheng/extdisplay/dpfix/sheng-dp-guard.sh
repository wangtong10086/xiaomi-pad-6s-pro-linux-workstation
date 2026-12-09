#!/system/bin/sh
# Xiaomi Pad 6S Pro 12.4 (sheng, SM8550-AB) Universal USB-C Dock & DisplayPort Stability Guard.
# Runs directly in foreground under Magisk service.d (never fork-and-exit in service.d).
#
# Architecture & kernel-verified invariants (msm_drm.ko / ps5169.ko disassembly):
# 1. Dynamic DPCD capability negotiation (0000..0013, 0060/0061/0090, 0202..0206, 0210..0217,
#    0246, 0400..040B, 0500..050B) + USB hub/billboard VID:PID identification.
# 2. Layered quirk resolution: built-in DPCD policy -> /system/etc/sheng/dock_quirks.conf ->
#    /data/adb/sheng-extdisplay/dock_quirks.conf -> dock_learned_quirks.conf.
# 3. Exact SM8550 widebus_mode=1 bandwidth formula:
#      uncompressed 24bpp: max_pclk_khz = min(675000, (link_rate_khz * lanes) / 6)
#      DSC enabled:        max_pclk_khz = 675000
#    NEVER caps 4-Lane direct cables to 2-Lane 270000kHz; ALWAYS keeps max_bw_code=30
#    (msm_drm falls back to RBR 1-lane if max_bw_code < sink DPCD) and ONLY writes valid
#    discrete max_lclk_khz in {162000, 270000, 540000, 810000}.
# 4. Smart DSC policy + self-learning blacklist:
#      Direct native DP displays (DPCD 0x0005 bit0 == 0) allow DSC by default;
#      DP-to-HDMI/VGA branch bridges (bit0 == 1) default to uncompressed (dsc=0, fec=0)
#      and support opt-in `dsc=trial` (via `sheng-dock-ctl trial-dsc`) with automatic
#      self-learning rollback into dock_learned_quirks.conf on fast disconnect / black screen.
# 5. DPCD 0x0246 bit5 (TEST_CRC_SUPPORTED) & sink_crc=0 quirk handling:
#      msm_drm dp_debug_read_crc returns 0000 on bridges without sink CRC support; skip
#      DP_SINK_ZERO cleanly and validate via lane lock (0202/0203/0204) + symbol errors
#      (0210..0217) + active clocked source stream.
# 6. Strict drm_dp/dpcd 4-hex-char safety (writing >=6 bytes hijacks AUX into sim mode!),
#    strict drm_dp/crc clock guard, zero ps5169 eq/gain writes (kernel ~mask bug),
#    zero persistent debugfs mounts (debugfs_mounts=0), universal idle USB3 NIC quiesce,
#    vendor batterysecret pause/resume while DP active, and 0.00% idle CPU event-driven wait.

STATE_DIR="${DP_STATE_DIR:-/data/adb/sheng-extdisplay}"
SYS_QUIRKS_FILE="${DP_SYS_QUIRKS_FILE:-/system/etc/sheng/dock_quirks.conf}"
USER_QUIRKS_FILE="$STATE_DIR/dock_quirks.conf"
LEARNED_QUIRKS_FILE="$STATE_DIR/dock_learned_quirks.conf"
DOCK_PROFILE_FILE="$STATE_DIR/dock_profile.env"
DP_GUARD_CMD_FILE="$STATE_DIR/dp_guard_cmd"
PID_FILE="$STATE_DIR/dp-guard.pid"
STABILIZING_FLAG="$STATE_DIR/dp_stabilizing"
DP_FAULT_FILE="$STATE_DIR/dp_link_fault"
DP_LOG_FILE="$STATE_DIR/dp-guard.log"
PREV_MCFR_FILE="$STATE_DIR/prev_mcfr"
BATTSECRET_PAUSED_FLAG="$STATE_DIR/batterysecret_paused"
USB2_UNBOUND_FLAG="$STATE_DIR/usb2_hub_unbound"

DP_STATUS_SYSFS="${DP_SYS_DRM_STATUS:-/sys/class/drm/card0-DP-1/status}"
DP_ENABLED_SYSFS="${DP_SYS_DRM_ENABLED:-/sys/class/drm/card0-DP-1/enabled}"
DP_DPMS_SYSFS="${DP_SYS_DRM_DPMS:-/sys/class/drm/card0-DP-1/dpms}"
EXT_CFG_FILE="${DP_EXT_CFG_FILE:-$STATE_DIR/config}"
EXT_STATE_FILE="${DP_EXT_STATE_FILE:-/data/user/0/com.xiaomi.sheng.extdisplay/files/state}"
TYPEC_PARTNER_DIR="${DP_SYS_TYPEC_PARTNER:-/sys/class/typec/port0/port0-partner}"
HAS_DP_SYSFS="${DP_SYS_HAS_DP:-/sys/class/qcom-battery/has_dp}"
USB_DEV_DIR="${DP_SYS_USB_DEV_DIR:-/sys/bus/usb/devices}"
USB2_HUB_DRV="${DP_SYS_USB2_HUB_DRV:-/sys/bus/usb/drivers/hub}"
LOG_TAG="sheng-dp-guard"

if [ "${SHENG_DP_GUARD_SOURCE_ONLY:-0}" != "1" ]; then
    mkdir -p "$STATE_DIR" 2>/dev/null || true
fi

IN_RECOVERY_LADDER=0
DSC_TRIAL_ACTIVE=0
DSC_TRIAL_START_SEC=0
DSC_TRIAL_KEY=""
DSC_TRIAL_WINDOW_SEC=15

# Active dock identity & resolved quirk defaults
DPCD_REV_HEX="00"
DPCD_REV_DEC=0
DPCD_MAX_BW_CODE=30
DPCD_MAX_RATE_KHZ=810000
DPCD_MAX_LANES=2
DPCD_IS_BRANCH=1
DPCD_DFP_TYPE=2
DPCD_OUI_SUPPORTED=0
DPCD_TEST_CRC_SUPPORTED=1
DPCD_0246_HEX="20"
DPCD_FEC_CAP=0
DPCD_DSC_CAP=0
DPCD_0206_HEX="00"
SINK_OUI="00-00-00"
SINK_DEVID=""
BRANCH_OUI="00-00-00"
BRANCH_DEVID=""
DOCK_OUI="00-00-00"
DOCK_DEVID=""
DOCK_USB_IDS=""
DOCK_KEY="default"
DOCK_LABEL="Unknown"

Q_DSC="auto"
Q_SSC="auto"
Q_SINK_CRC="auto"
Q_MAX_RATE_KHZ="auto"
Q_MAX_PCLK_KHZ="auto"
Q_USB3_QUIESCE="auto"
Q_COLD_SETTLE_S=""
Q_HDCP="auto"
Q_CONNECT_DELAY_MS=""
Q_DISCONNECT_DELAY_MS=""
Q_FORCE_MULTI_FUNC="0"
Q_NAME=""
Q_MATCHED_RULES=""

EFF_DSC=0
EFF_FEC=0
EFF_DSC_TRIAL=0
EFF_SSC=0
EFF_SINK_CRC=1
EFF_MAX_LCLK_KHZ=810000
EFF_MAX_PCLK_KHZ=270000
EFF_USB3_QUIESCE=1
EFF_COLD_SETTLE_S=7
EFF_HDCP="auto"
EFF_CONNECT_DELAY_MS=500
EFF_DISCONNECT_DELAY_MS=0
EFF_FORCE_MULTI_FUNC=0
EXPECTED_MAX_RATE_KHZ=810000
EXPECTED_MAX_BW_CODE=30
EXPECTED_LANES=2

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
DP_L0_ERR=0
DP_L1_ERR=0
DP_L2_ERR=0
DP_L3_ERR=0
DP_MAX_LANE_ERR=0
DP_LANE_LOCK_OK=1
DP_SINK_ZERO=0
DP_CRC_OK=1
DP_CRC_SUMMARY=""
CUR_DSC_EN=0
CUR_MAX_PCLK=675000

log_i() {
    if [ "${SHENG_DP_GUARD_SOURCE_ONLY:-0}" = "1" ]; then
        return 0
    fi
    log -t "$LOG_TAG" "$1" 2>/dev/null || true
    if [ -f "$DP_LOG_FILE" ]; then
        local sz
        sz=$(stat -c '%s' "$DP_LOG_FILE" 2>/dev/null || echo 0)
        [ "${sz:-0}" -gt 65536 ] && : > "$DP_LOG_FILE" 2>/dev/null || true
    fi
    printf '%s %s\n' "$(date '+%Y-%m-%d %H:%M:%S' 2>/dev/null || echo 0)" "$1" >> "$DP_LOG_FILE" 2>/dev/null || true
}

DP_ST="disconnected"
DP_EN_ST="disabled"
DP_DPMS_ST="Off"
DP_EXT_MODE=""
EXT_STATE_TS=""
EXT_STATE_MODE=""
EXT_STATE_ENABLED=""
EXT_STATE_POWER=""
# Cached SurfaceFlinger external display powerMode ("", "On", "Off", ...).
# Authoritative on SM8550 QTI SDM whenever non-empty (overrides stale MODE=disabled).
DP_SF_POWER_MODE=""
# Tracks last applied MCFR lock state: "" (uninitialized), "1" (mcfr=0 locked), "0" (restored prev).
MCFR_LOCKED_STATE=""
PREV_EXT_MODE_FOR_MCFR=""
PREV_SYSFS_LIT_FOR_MCFR=""
LAST_EXT_CFG_MODE=""
LAST_EXT_STATE_TS=""
MCFR_PENDING_SETTLE=0
MCFR_JUST_ENABLED=0

read_dp_status() {
    DP_ST="disconnected"
    if [ -r "$DP_STATUS_SYSFS" ]; then
        local _st=""
        read -r _st < "$DP_STATUS_SYSFS" 2>/dev/null || true
        [ -n "$_st" ] && DP_ST="$_st"
    fi
}

# Zero-fork read of ShengExtDisplay state file (ts, mode, enabled, state).
read_ext_state_info() {
    EXT_STATE_TS=""
    EXT_STATE_MODE=""
    EXT_STATE_ENABLED=""
    EXT_STATE_POWER=""
    if [ -r "$EXT_STATE_FILE" ]; then
        local _k="" _v=""
        while IFS='=' read -r _k _v || [ -n "$_k" ]; do
            case "$_k" in
                ts) EXT_STATE_TS="$_v" ;;
                mode) EXT_STATE_MODE="$_v" ;;
                enabled) EXT_STATE_ENABLED="$_v" ;;
                state) EXT_STATE_POWER="$_v" ;;
            esac
        done < "$EXT_STATE_FILE" 2>/dev/null || true
    fi
}

# Zero-fork read of kernel DRM connector power state (status/enabled/dpms) + ShengExtDisplay config/state.
# Clears stale DP_SF_POWER_MODE when sysfs or MODE transitions back toward actively lit.
read_dp_power_state() {
    read_dp_status
    DP_EN_ST="disabled"
    DP_DPMS_ST="Off"
    local _sysfs_lit=0
    if [ "$DP_ST" = "connected" ]; then
        if [ -r "$DP_ENABLED_SYSFS" ]; then
            DP_EN_ST=""
            read -r DP_EN_ST < "$DP_ENABLED_SYSFS" 2>/dev/null || true
        else
            DP_EN_ST="enabled"
        fi
        if [ -r "$DP_DPMS_SYSFS" ]; then
            DP_DPMS_ST=""
            read -r DP_DPMS_ST < "$DP_DPMS_SYSFS" 2>/dev/null || true
        else
            DP_DPMS_ST="On"
        fi
        if [ "$DP_EN_ST" = "enabled" ] && [ "$DP_DPMS_ST" = "On" ]; then
            _sysfs_lit=1
        fi
    fi

    DP_EXT_MODE=""
    if [ -r "$EXT_CFG_FILE" ]; then
        local _k="" _v=""
        while IFS='=' read -r _k _v || [ -n "$_k" ]; do
            if [ "$_k" = "MODE" ]; then
                DP_EXT_MODE="$_v"
                break
            fi
        done < "$EXT_CFG_FILE" 2>/dev/null || true
    fi

    read_ext_state_info

    if [ "$PREV_SYSFS_LIT_FOR_MCFR" = "0" ] && [ "$_sysfs_lit" = "1" ]; then
        DP_SF_POWER_MODE=""
    fi
    if [ "$PREV_EXT_MODE_FOR_MCFR" = "disabled" ] && [ "$DP_EXT_MODE" != "disabled" ]; then
        DP_SF_POWER_MODE=""
    fi
    PREV_SYSFS_LIT_FOR_MCFR="$_sysfs_lit"
    PREV_EXT_MODE_FOR_MCFR="$DP_EXT_MODE"
}

# Zero-fork check: returns 0 ONLY while external DP is actively lit.
# Precedence:
#   1. Kernel DRM sysfs (status==connected, enabled==enabled, dpms==On)
#   2. Live SurfaceFlinger external powerMode whenever known (On ALWAYS takes precedence
#      over stale MODE=disabled, e.g. if Android ShellDesktopMode re-enables Display 19!)
#   3. Fallback when DP_SF_POWER_MODE is empty: ShengExtDisplay config/state (MODE=disabled
#      is treated as inactive unless state file explicitly reports enabled=1 or state=ON).
is_dp_actively_lit() {
    read_dp_power_state
    [ "$DP_ST" = "connected" ] || return 1
    [ "$DP_EN_ST" = "enabled" ] || return 1
    [ "$DP_DPMS_ST" = "On" ] || return 1
    if [ -n "$DP_SF_POWER_MODE" ]; then
        [ "$DP_SF_POWER_MODE" = "On" ] && return 0
        return 1
    fi
    if [ "$DP_EXT_MODE" = "disabled" ]; then
        if [ "$EXT_STATE_MODE" = "disabled" ] && { [ "$EXT_STATE_ENABLED" = "1" ] || [ "$EXT_STATE_POWER" = "ON" ]; }; then
            return 0
        fi
        return 1
    fi
    return 0
}

# Query SurfaceFlinger external display powerMode on SM8550 (where QTI SDM keeps card0-DP-1
# enabled=enabled & dpms=On even when Display 19 is powerMode=Off via disable-display/power-off).
# Invoked on connect, steady-state ticks, and config/state changes whenever sysfs is lit.
refresh_dp_sf_power_state() {
    DP_SF_POWER_MODE=""
    if [ -n "${DP_MOCK_SF_POWER_MODE:-}" ]; then
        DP_SF_POWER_MODE="$DP_MOCK_SF_POWER_MODE"
        return 0
    fi
    if [ "${SHENG_DP_GUARD_SOURCE_ONLY:-0}" = "1" ]; then
        return 0
    fi
    local sf_mode=""
    sf_mode=$(dumpsys SurfaceFlinger --displays 2>/dev/null | awk '
        /^Display [0-9]+/ { in_ext=0; next }
        /connectionType=External/ { in_ext=1; saw_ext=1; next }
        in_ext && /powerMode=/ {
            m=$0
            sub(/.*powerMode=/, "", m)
            sub(/[[:space:]].*/, "", m)
            if (m == "On") { any_on=1 }
            else if (last_off == "") { last_off=m }
            in_ext=0
        }
        END {
            if (any_on) print "On"
            else if (saw_ext && last_off != "") print last_off
        }
    ')
    DP_SF_POWER_MODE="$sf_mode"
}

is_typec_plugged() {
    [ -d "$TYPEC_PARTNER_DIR" ]
}

has_typec_dp() {
    local v="0"
    if [ -r "$HAS_DP_SYSFS" ]; then
        read -r v < "$HAS_DP_SYSFS" 2>/dev/null || v="0"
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
        if [ -d "$USB_DEV_DIR/2-0:1.0" ] && [ ! -e "$USB2_HUB_DRV/2-0:1.0" ] && [ -w "$USB2_HUB_DRV/bind" ]; then
            echo 2-0:1.0 > "$USB2_HUB_DRV/bind" 2>/dev/null || true
            log_i "Rebound usb2 root hub 2-0:1.0 ($reason)"
        fi
    fi
}

# ---------------------------------------------------------------------------
# Shared debugfs/DPCD atomic lock + transient debugfs mount helper
# Prevents concurrent drm_dp/dpcd offset clobbering between sheng-dp-guard.sh
# and sheng-dock-ctl diag. ALWAYS released/unmounted before return or sleep.
# ---------------------------------------------------------------------------
DP_DBG_LOCK_DIR="$STATE_DIR/.dp_debugfs.lock"
DP_DBG_LOCK_HELD=0
DBG_MNT_ACTIVE=""
DBG_MNT_MOUNTED=0

acquire_dp_debugfs_lock() {
    mkdir -p "$STATE_DIR" 2>/dev/null || true
    local tries=0 holder=""
    while [ "$tries" -lt 100 ]; do
        if mkdir "$DP_DBG_LOCK_DIR" 2>/dev/null; then
            printf '%s\n' "$$" > "$DP_DBG_LOCK_DIR/pid" 2>/dev/null || true
            DP_DBG_LOCK_HELD=1
            return 0
        fi
        holder=""
        [ -r "$DP_DBG_LOCK_DIR/pid" ] && read -r holder < "$DP_DBG_LOCK_DIR/pid" 2>/dev/null || true
        if [ -n "$holder" ] && [ ! -d "/proc/$holder" ]; then
            rm -rf "$DP_DBG_LOCK_DIR" 2>/dev/null || true
            continue
        fi
        if [ "$tries" -ge 60 ] && [ -z "$holder" ]; then
            rm -rf "$DP_DBG_LOCK_DIR" 2>/dev/null || true
            continue
        fi
        sleep 0.05
        tries=$((tries + 1))
    done
    return 1
}

release_dp_debugfs_lock() {
    if [ "$DP_DBG_LOCK_HELD" -eq 1 ]; then
        local holder=""
        [ -r "$DP_DBG_LOCK_DIR/pid" ] && read -r holder < "$DP_DBG_LOCK_DIR/pid" 2>/dev/null || true
        if [ -z "$holder" ] || [ "$holder" = "$$" ]; then
            rm -rf "$DP_DBG_LOCK_DIR" 2>/dev/null || true
        fi
        DP_DBG_LOCK_HELD=0
    fi
}

open_dp_debugfs() {
    DBG_MNT_ACTIVE=""
    DBG_MNT_MOUNTED=0
    acquire_dp_debugfs_lock || return 1
    if [ -n "${DP_DEBUGFS_ROOT:-}" ]; then
        if [ -d "$DP_DEBUGFS_ROOT/drm_dp" ]; then
            DBG_MNT_ACTIVE="$DP_DEBUGFS_ROOT"
            return 0
        fi
        release_dp_debugfs_lock
        return 1
    fi
    local mnt="/dev/.dp_guard_$$"
    if mkdir -p "$mnt" 2>/dev/null; then
        if mount -t debugfs none "$mnt" 2>/dev/null; then
            DBG_MNT_ACTIVE="$mnt"
            DBG_MNT_MOUNTED=1
            return 0
        fi
        rmdir "$mnt" 2>/dev/null || true
    fi
    release_dp_debugfs_lock
    return 1
}

close_dp_debugfs() {
    if [ "$DBG_MNT_MOUNTED" -eq 1 ] && [ -n "$DBG_MNT_ACTIVE" ]; then
        umount "$DBG_MNT_ACTIVE" 2>/dev/null || true
        rmdir "$DBG_MNT_ACTIVE" 2>/dev/null || true
    fi
    DBG_MNT_ACTIVE=""
    DBG_MNT_MOUNTED=0
    release_dp_debugfs_lock
}

# ---------------------------------------------------------------------------
# Kernel-verified DP math & safety helpers (msm_drm.ko disassembly)
# ---------------------------------------------------------------------------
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

# STRICTLY validate 4-hex-char DPCD offset before writing drm_dp/dpcd AND verify
# output prefix matches "${off}:" (retrying once on mismatch).
# Writing >=6 bytes calls dp_debug_enable_sim_mode() and hijacks real AUX!
dpcd_read_byte_mounted() {
    local dpcd_node="$1"
    local off="$2"
    case "$off" in
        [0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F]) ;;
        *) return 1 ;;
    esac
    [ -w "$dpcd_node" ] || return 1
    local want_prefix raw got_prefix val _rest attempt=0
    want_prefix=$(printf '%s:' "$off" | tr 'A-F' 'a-f')
    while [ "$attempt" -lt 2 ]; do
        printf '%s' "$off" > "$dpcd_node" 2>/dev/null || return 1
        if [ -n "${DP_DEBUGFS_ROOT:-}" ]; then
            printf '%s\n' "$off" >> "${DP_DEBUGFS_ROOT}/dpcd_writes.log" 2>/dev/null || true
            if [ -r "${DP_DEBUGFS_ROOT}/drm_dp/dpcd_regs/${off}" ]; then
                raw=$(cat "${DP_DEBUGFS_ROOT}/drm_dp/dpcd_regs/${off}" 2>/dev/null || true)
            else
                raw=$(cat "$dpcd_node" 2>/dev/null || true)
            fi
        else
            raw=$(cat "$dpcd_node" 2>/dev/null || true)
        fi
        got_prefix="" val=""
        read -r got_prefix val _rest <<EOF
$raw
EOF
        got_prefix=$(printf '%s' "$got_prefix" | tr 'A-F' 'a-f')
        if [ "$got_prefix" = "$want_prefix" ] && [ -n "$val" ]; then
            printf '%s\n' "$val"
            return 0
        fi
        attempt=$((attempt + 1))
    done
    return 1
}

# Read cached DPCD 0000..0013 (20 bytes, ZERO AUX transactions in msm_drm),
# verifying "0000:" prefix with 1x retry against concurrent readers.
dpcd_read_block00_mounted() {
    local dpcd_node="$1"
    [ -w "$dpcd_node" ] || return 1
    local raw got_prefix _rest attempt=0
    while [ "$attempt" -lt 2 ]; do
        printf '0000' > "$dpcd_node" 2>/dev/null || return 1
        if [ -n "${DP_DEBUGFS_ROOT:-}" ]; then
            printf '0000\n' >> "${DP_DEBUGFS_ROOT}/dpcd_writes.log" 2>/dev/null || true
            if [ -r "${DP_DEBUGFS_ROOT}/drm_dp/dpcd_regs/0000" ]; then
                raw=$(cat "${DP_DEBUGFS_ROOT}/drm_dp/dpcd_regs/0000" 2>/dev/null || true)
            else
                raw=$(cat "$dpcd_node" 2>/dev/null || true)
            fi
        else
            raw=$(cat "$dpcd_node" 2>/dev/null || true)
        fi
        got_prefix=""
        read -r got_prefix _rest <<EOF
$raw
EOF
        if [ "$got_prefix" = "0000:" ] && [ -n "$_rest" ]; then
            printf '%s\n' "$raw"
            return 0
        fi
        attempt=$((attempt + 1))
    done
    return 1
}

# Discrete SM8550 Qualcomm DP link clocks ONLY (non-standard values trigger RBR 1-lane fallback!)
sanitize_lclk_khz() {
    local v="$1"
    case "$v" in
        ''|*[!0-9]*) echo 810000; return 0 ;;
    esac
    if [ "$v" -le 162000 ]; then
        echo 162000
    elif [ "$v" -le 270000 ]; then
        echo 270000
    elif [ "$v" -le 540000 ]; then
        echo 540000
    else
        echo 810000
    fi
}

bw_code_to_rate_khz() {
    case "$1" in
        6|06)  echo 162000 ;;
        10|0a|0A) echo 270000 ;;
        20|14) echo 540000 ;;
        30|1e|1E) echo 810000 ;;
        *)     echo 810000 ;;
    esac
}

rate_khz_to_bw_code() {
    case "$1" in
        162000) echo 6 ;;
        270000) echo 10 ;;
        540000) echo 20 ;;
        810000) echo 30 ;;
        *)      echo 30 ;;
    esac
}

# Exact msm_drm widebus_mode=1 max_pclk_khz ceiling (dp_display_validate_mode 0x4724c):
#   DSC enabled:        675000 (1350 MHz pixel clock)
#   Uncompressed 24bpp: min(675000, (rate_khz * lanes) / 6)
compute_max_pclk_khz() {
    local rate_khz="$1"
    local lanes="$2"
    local dsc_en="$3"
    if [ "$dsc_en" -eq 1 ]; then
        echo 675000
        return 0
    fi
    case "$rate_khz" in ''|*[!0-9]*) rate_khz=810000 ;; esac
    case "$lanes" in 1|2|4) ;; *) lanes=2 ;; esac
    local pclk=$(( (rate_khz * lanes) / 6 ))
    [ "$pclk" -gt 675000 ] && pclk=675000
    [ "$pclk" -lt 54000 ] && pclk=54000
    echo "$pclk"
}

hex_bytes_to_ascii() {
    local out="" b d ch
    for b in "$@"; do
        d=$(hex_byte_to_dec "$b")
        [ "$d" -eq 0 ] && break
        if [ "$d" -ge 33 ] && [ "$d" -le 126 ]; then
            ch=$(awk -v n="$d" 'BEGIN { printf "%c", n }')
            out="${out}${ch}"
        fi
    done
    printf '%s' "$out"
}

upper_oui() {
    printf '%s-%s-%s' "$1" "$2" "$3" | tr 'a-f' 'A-F'
}

cleanup_all() {
    IN_RECOVERY_LADDER=0
    rm -f "$STABILIZING_FLAG" 2>/dev/null || true
    close_dp_debugfs
    if [ -z "${DP_DEBUGFS_ROOT:-}" ]; then
        for d in /dev/.dp_guard_*; do
            [ -d "$d" ] || continue
            umount "$d" 2>/dev/null || true
            rmdir "$d" 2>/dev/null || true
        done
    fi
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

read_typec_power_diag() {
    local pr="?" dr="?" cc="?" vbus="?" cur="?" u2="?"
    [ -r /sys/class/typec/port0/power_role ] && read -r pr < /sys/class/typec/port0/power_role 2>/dev/null || true
    [ -r /sys/class/typec/port0/data_role ] && read -r dr < /sys/class/typec/port0/data_role 2>/dev/null || true
    [ -r /sys/class/qcom-battery/cc_orientation ] && read -r cc < /sys/class/qcom-battery/cc_orientation 2>/dev/null || true
    [ -r /sys/class/power_supply/usb/voltage_now ] && read -r vbus < /sys/class/power_supply/usb/voltage_now 2>/dev/null || true
    [ -r /sys/class/power_supply/usb/current_now ] && read -r cur < /sys/class/power_supply/usb/current_now 2>/dev/null || true
    if [ -e "$USB2_HUB_DRV/2-0:1.0" ]; then
        [ -r "$USB_DEV_DIR/usb2/power/runtime_status" ] && read -r u2 < "$USB_DEV_DIR/usb2/power/runtime_status" 2>/dev/null || true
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
        log_i "Locked match-content-frame-rate-pref=0 (prev=${cur:-1}) while external DP actively lit"
    fi
    MCFR_LOCKED_STATE="1"
}

restore_internal_refresh_rate() {
    local reason="${1:-external DP off or disconnected}"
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
        log_i "Restored match-content-frame-rate-pref=$prev ($reason)"
    fi
    MCFR_LOCKED_STATE="0"
}

# Reconcile match-content-frame-rate-pref against actual external DP lit state.
# Zero forks when state has not changed since the last reconciliation (force=0).
sync_mcfr_for_dp_power() {
    local force="${1:-0}"
    local want_locked=0
    if is_dp_actively_lit; then
        want_locked=1
    fi
    if [ "$force" -eq 0 ] && [ "$MCFR_LOCKED_STATE" = "$want_locked" ]; then
        return 0
    fi
    if [ "$want_locked" -eq 1 ]; then
        lock_external_refresh_rate
    else
        local reason="external DP inactive"
        if [ "$DP_ST" != "connected" ]; then
            reason="DP disconnected"
        elif [ "$DP_EN_ST" != "enabled" ]; then
            reason="DP enabled=${DP_EN_ST:-empty}"
        elif [ "$DP_DPMS_ST" != "On" ]; then
            reason="DP dpms=${DP_DPMS_ST:-empty}"
        elif [ -n "$DP_SF_POWER_MODE" ] && [ "$DP_SF_POWER_MODE" != "On" ]; then
            reason="SurfaceFlinger powerMode=${DP_SF_POWER_MODE}"
        elif [ "$DP_EXT_MODE" = "disabled" ]; then
            reason="extdisplay MODE=disabled"
        fi
        restore_internal_refresh_rate "$reason"
    fi
}

# Reconcile DP power state & MCFR on wakeups, steady-state ticks, and right before sleeping
# (eliminates lost-wakeup races when config/state changes while a steady-state tick is executing).
# Performs ZERO forks when status/enabled/dpms/config/state are unchanged and force_sf=0.
reconcile_dp_power_and_mcfr() {
    local force_sf="${1:-0}"
    local prev_mode="$LAST_EXT_CFG_MODE"
    local prev_ts="$LAST_EXT_STATE_TS"

    read_dp_power_state

    local cfg_changed=0 state_changed=0
    if [ "$DP_EXT_MODE" != "$prev_mode" ]; then
        cfg_changed=1
        LAST_EXT_CFG_MODE="$DP_EXT_MODE"
    fi
    if [ "$EXT_STATE_TS" != "$prev_ts" ]; then
        state_changed=1
        LAST_EXT_STATE_TS="$EXT_STATE_TS"
    fi

    # Transitioning from MODE=disabled -> active mode (extend/mirror/external_only):
    # proactively lock mcfr=0 BEFORE SurfaceFlinger finishes enabling external DP so
    # 2560x1440@120Hz never thrashes to 60Hz during bringup.
    if [ "$cfg_changed" -eq 1 ] && [ "$prev_mode" = "disabled" ] && [ "$DP_EXT_MODE" != "disabled" ]; then
        DP_SF_POWER_MODE=""
        MCFR_PENDING_SETTLE=0
        MCFR_JUST_ENABLED=1
        sync_mcfr_for_dp_power
        return 0
    fi

    if [ "$DP_ST" = "connected" ] && [ "$DP_EN_ST" = "enabled" ] && [ "$DP_DPMS_ST" = "On" ]; then
        if [ "$force_sf" -eq 1 ] || [ "$cfg_changed" -eq 1 ] || [ "$state_changed" -eq 1 ]; then
            refresh_dp_sf_power_state
        fi
        # When MODE just switched to disabled while SF is still On (daemon hasn't finished
        # disable-display yet), arm a single bounded 1.5s settle re-check; clear once state
        # updates or SF goes Off (never loops if ShellDesktopMode keeps Display 19 On!).
        if [ "$cfg_changed" -eq 1 ] && [ "$DP_EXT_MODE" = "disabled" ] && [ "$DP_SF_POWER_MODE" = "On" ] && [ "$state_changed" -eq 0 ]; then
            MCFR_PENDING_SETTLE=1
        elif [ "$state_changed" -eq 1 ] || [ "$DP_SF_POWER_MODE" != "On" ]; then
            MCFR_PENDING_SETTLE=0
        fi
    else
        DP_SF_POWER_MODE=""
        MCFR_PENDING_SETTLE=0
    fi

    sync_mcfr_for_dp_power
}

# ---------------------------------------------------------------------------
# Universal USB3 Idle-NIC Crosstalk Quiesce
# Never touches active carrier==1 Ethernet, USB3 storage/capture/audio, or usb1 HID.
# ---------------------------------------------------------------------------
enable_idle_usb3_autosuspend() {
    [ "$EFF_USB3_QUIESCE" -eq 0 ] && return 0
    local delay_ms="${1:-500}"
    local d ctrl cur_delay cls netdir carrier has_active_link is_net
    for d in "$USB_DEV_DIR"/2-*; do
        [ -d "$d" ] || continue
        case "$(basename "$d")" in
            *:*) continue ;;
        esac
        [ -w "$d/power/control" ] || continue
        cls=""
        [ -r "$d/bDeviceClass" ] && read -r cls < "$d/bDeviceClass" 2>/dev/null || true
        ctrl=""
        read -r ctrl < "$d/power/control" 2>/dev/null || continue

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

        if [ "$is_net" -eq 1 ] && [ "$has_active_link" -eq 0 ]; then
            echo "$delay_ms" > "$d/power/autosuspend_delay_ms" 2>/dev/null || true
            echo auto > "$d/power/control" 2>/dev/null || true
            log_i "Enabled USB3 runtime autosuspend (${delay_ms}ms) on idle NIC $(basename "$d") to prevent DP HBR3 crosstalk"
        fi
    done
    return 0
}

has_active_or_non_nic_usb3_device() {
    local d cls netdir carrier is_net
    for d in "$USB_DEV_DIR"/2-*; do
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
        if [ "$is_net" -eq 0 ]; then
            return 0
        fi
    done
    return 1
}

is_any_usb2_active() {
    local d st
    for d in "$USB_DEV_DIR/usb2" "$USB_DEV_DIR"/2-*; do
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

unbind_idle_usb2_hub_cleanly() {
    [ "$EFF_USB3_QUIESCE" -eq 0 ] && return 1
    local reason="${1:-crosstalk_quiesce}"
    [ -e "$USB2_HUB_DRV/2-0:1.0" ] || return 0
    if has_active_or_non_nic_usb3_device; then
        log_i "Preserving usb2 5Gbps hub (active carrier==1 Ethernet or non-NIC USB3 device present)"
        return 1
    fi
    if [ -w "$USB2_HUB_DRV/unbind" ]; then
        if echo 2-0:1.0 > "$USB2_HUB_DRV/unbind" 2>/dev/null; then
            echo 1 > "$USB2_UNBOUND_FLAG" 2>/dev/null || true
            log_i "Unbound idle usb2 hub 2-0:1.0 ($reason); USB NIC falls back to USB2 480M, usb1 HID untouched"
            return 0
        fi
    fi
    return 1
}

quiesce_usb3_before_retrain() {
    [ "$EFF_USB3_QUIESCE" -eq 0 ] && return 0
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

# ---------------------------------------------------------------------------
# DP Debug Snapshot, Full DPCD Capability Probe & USB Dock Identity
# ---------------------------------------------------------------------------
parse_dp_debug_text() {
    local raw="$1"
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
}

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
    local raw=""
    if open_dp_debugfs; then
        raw=$(cat "$DBG_MNT_ACTIVE/drm_dp/dp_debug" 2>/dev/null || true)
        close_dp_debugfs
    fi
    [ -z "$raw" ] && return 1
    parse_dp_debug_text "$raw"
    return 0
}

scan_usb_dock_ids() {
    DOCK_USB_IDS=""
    USB_BILLBOARD_ID=""
    USB_HUB_ID=""
    USB_DOCK_MATCH_ID=""
    local d vid pid vp cls prod
    for d in "$USB_DEV_DIR"/*; do
        [ -d "$d" ] || continue
        case "$(basename "$d")" in
            *:*) continue ;;
        esac
        [ -r "$d/idVendor" ] && [ -r "$d/idProduct" ] || continue
        vid="" pid=""
        read -r vid < "$d/idVendor" 2>/dev/null || continue
        read -r pid < "$d/idProduct" 2>/dev/null || continue
        vid=$(printf '%s' "$vid" | tr 'A-F' 'a-f')
        pid=$(printf '%s' "$pid" | tr 'A-F' 'a-f')
        [ "$vid" = "1d6b" ] && continue
        vp="${vid}:${pid}"
        case " $DOCK_USB_IDS " in
            *" $vp "*) ;;
            *) DOCK_USB_IDS="${DOCK_USB_IDS:+$DOCK_USB_IDS }$vp" ;;
        esac
        cls="" prod=""
        [ -r "$d/bDeviceClass" ] && read -r cls < "$d/bDeviceClass" 2>/dev/null || true
        [ -r "$d/product" ] && read -r prod < "$d/product" 2>/dev/null || true
        if [ "$cls" = "11" ]; then
            [ -z "$USB_BILLBOARD_ID" ] && USB_BILLBOARD_ID="$vp"
        elif [ "$cls" = "09" ]; then
            [ -z "$USB_HUB_ID" ] && USB_HUB_ID="$vp"
        else
            case "$prod" in
                *[Bb]illboard*)
                    [ -z "$USB_BILLBOARD_ID" ] && USB_BILLBOARD_ID="$vp"
                    ;;
            esac
        fi
        # Dedicated Xiaomi dock / non-NIC dock device recognition
        case "$vp" in
            2717:50bb) USB_DOCK_MATCH_ID="$vp" ;;
        esac
    done
}

# Full DPCD capability probe + USB dock ID discovery (transient debugfs mount, 0 leaks).
probe_dock_identity() {
    DPCD_REV_HEX="00"
    DPCD_REV_DEC=0
    DPCD_MAX_BW_CODE=30
    DPCD_MAX_RATE_KHZ=810000
    DPCD_MAX_LANES=2
    DPCD_IS_BRANCH=1
    DPCD_DFP_TYPE=2
    DPCD_OUI_SUPPORTED=0
    DPCD_TEST_CRC_SUPPORTED=1
    DPCD_0246_HEX="20"
    DPCD_FEC_CAP=0
    DPCD_DSC_CAP=0
    DPCD_0206_HEX="00"
    SINK_OUI="00-00-00"
    SINK_DEVID=""
    BRANCH_OUI="00-00-00"
    BRANCH_DEVID=""
    DOCK_OUI="00-00-00"
    DOCK_DEVID=""
    CUR_DSC_EN=0
    CUR_MAX_PCLK=675000

    scan_usb_dock_ids

    local raw00="" b0246="" b0060="" b0061="" b0090="" b0206=""
    local s0="" s1="" s2="" s3="" s4="" s5="" s6="" s7="" s8=""
    local r0="" r1="" r2="" r3="" r4="" r5="" r6="" r7="" r8=""
    local raw_dsc="" raw_pclk="" raw_dbg=""

    if open_dp_debugfs; then
        local dpdir="$DBG_MNT_ACTIVE/drm_dp"
        raw_dbg=$(cat "$dpdir/dp_debug" 2>/dev/null || true)
        [ -r "$dpdir/dsc_feature_enable" ] && read -r raw_dsc < "$dpdir/dsc_feature_enable" 2>/dev/null || true
        [ -r "$dpdir/max_pclk_khz" ] && read -r raw_pclk < "$dpdir/max_pclk_khz" 2>/dev/null || true
        if [ -w "$dpdir/dpcd" ]; then
            raw00=$(dpcd_read_block00_mounted "$dpdir/dpcd" || true)
            b0246=$(dpcd_read_byte_mounted "$dpdir/dpcd" 0246 || true)
            b0060=$(dpcd_read_byte_mounted "$dpdir/dpcd" 0060 || true)
            b0061=$(dpcd_read_byte_mounted "$dpdir/dpcd" 0061 || true)
            b0090=$(dpcd_read_byte_mounted "$dpdir/dpcd" 0090 || true)
            b0206=$(dpcd_read_byte_mounted "$dpdir/dpcd" 0206 || true)
            s0=$(dpcd_read_byte_mounted "$dpdir/dpcd" 0400 || true)
            s1=$(dpcd_read_byte_mounted "$dpdir/dpcd" 0401 || true)
            s2=$(dpcd_read_byte_mounted "$dpdir/dpcd" 0402 || true)
            s3=$(dpcd_read_byte_mounted "$dpdir/dpcd" 0403 || true)
            s4=$(dpcd_read_byte_mounted "$dpdir/dpcd" 0404 || true)
            s5=$(dpcd_read_byte_mounted "$dpdir/dpcd" 0405 || true)
            s6=$(dpcd_read_byte_mounted "$dpdir/dpcd" 0406 || true)
            s7=$(dpcd_read_byte_mounted "$dpdir/dpcd" 0407 || true)
            s8=$(dpcd_read_byte_mounted "$dpdir/dpcd" 0408 || true)
            r0=$(dpcd_read_byte_mounted "$dpdir/dpcd" 0500 || true)
            r1=$(dpcd_read_byte_mounted "$dpdir/dpcd" 0501 || true)
            r2=$(dpcd_read_byte_mounted "$dpdir/dpcd" 0502 || true)
            r3=$(dpcd_read_byte_mounted "$dpdir/dpcd" 0503 || true)
            r4=$(dpcd_read_byte_mounted "$dpdir/dpcd" 0504 || true)
            r5=$(dpcd_read_byte_mounted "$dpdir/dpcd" 0505 || true)
            r6=$(dpcd_read_byte_mounted "$dpdir/dpcd" 0506 || true)
            r7=$(dpcd_read_byte_mounted "$dpdir/dpcd" 0507 || true)
            r8=$(dpcd_read_byte_mounted "$dpdir/dpcd" 0508 || true)
        fi
        close_dp_debugfs
    fi

    [ -n "$raw_dbg" ] && parse_dp_debug_text "$raw_dbg"
    case "$raw_dsc" in
        1|Y|y|true) CUR_DSC_EN=1 ;;
        *) CUR_DSC_EN=0 ;;
    esac
    CUR_MAX_PCLK=$(printf '%s\n' "$raw_pclk" | sed -n 's/.*max_pclk_khz *= *\([0-9][0-9]*\).*/\1/p' | head -n 1)
    if [ -z "$CUR_MAX_PCLK" ]; then
        case "$raw_pclk" in
            ''|*[!0-9]*) CUR_MAX_PCLK=675000 ;;
            *) CUR_MAX_PCLK="$raw_pclk" ;;
        esac
    fi

    # Parse 20 cached bytes from DPCD 0000: "0000: b0 b1 b2 b3 b4 b5 b6 b7 ..."
    if [ -n "$raw00" ]; then
        local _hdr b00 b01 b02 b03 b04 b05 b06 b07 _rest
        read -r _hdr b00 b01 b02 b03 b04 b05 b06 b07 _rest <<EOF
$raw00
EOF
        if [ -n "$b00" ] && [ -n "$b01" ] && [ -n "$b02" ]; then
            DPCD_REV_HEX="$b00"
            DPCD_REV_DEC=$(hex_byte_to_dec "$b00")
            local d01 d02 d05 d07
            d01=$(hex_byte_to_dec "$b01")
            d02=$(hex_byte_to_dec "$b02")
            d05=$(hex_byte_to_dec "${b05:-00}")
            d07=$(hex_byte_to_dec "${b07:-00}")
            case "$d01" in
                6|10|20|30)
                    DPCD_MAX_BW_CODE="$d01"
                    DPCD_MAX_RATE_KHZ=$(bw_code_to_rate_khz "$d01")
                    ;;
            esac
            local ml=$((d02 & 31))
            case "$ml" in
                1|2|4) DPCD_MAX_LANES="$ml" ;;
            esac
            DPCD_IS_BRANCH=$((d05 & 1))
            DPCD_DFP_TYPE=$(( (d05 >> 1) & 3 ))
            DPCD_OUI_SUPPORTED=$(( (d07 >> 7) & 1 ))
        fi
    fi

    if [ -n "$b0246" ]; then
        DPCD_0246_HEX="$b0246"
        local d246
        d246=$(hex_byte_to_dec "$b0246")
        if [ $((d246 & 32)) -ne 0 ]; then
            DPCD_TEST_CRC_SUPPORTED=1
        else
            DPCD_TEST_CRC_SUPPORTED=0
        fi
    fi

    [ -n "$b0206" ] && DPCD_0206_HEX="$b0206"

    # Exact msm_drm DSC/FEC capability rule (dp_panel_get_mode_bpp 0x28548):
    #   fec_cap: dpcd[0x00]>=0x14 && (dpcd[0x90]&1)
    #   dsc_cap: fec_cap && dpcd[0x60]!=0 && dpcd[0x61]>0x10
    local d60 d61 d90
    d60=$(hex_byte_to_dec "${b0060:-00}")
    d61=$(hex_byte_to_dec "${b0061:-00}")
    d90=$(hex_byte_to_dec "${b0090:-00}")
    if [ "$DPCD_REV_DEC" -ge 20 ] && [ $((d90 & 1)) -ne 0 ]; then
        DPCD_FEC_CAP=1
        if [ "$d60" -ne 0 ] && [ "$d61" -gt 16 ]; then
            DPCD_DSC_CAP=1
        fi
    fi

    if [ -n "$s0" ] && [ -n "$s1" ] && [ -n "$s2" ]; then
        SINK_OUI=$(upper_oui "$s0" "$s1" "$s2")
        SINK_DEVID=$(hex_bytes_to_ascii "$s3" "$s4" "$s5" "$s6" "$s7" "$s8")
    fi
    if [ -n "$r0" ] && [ -n "$r1" ] && [ -n "$r2" ]; then
        BRANCH_OUI=$(upper_oui "$r0" "$r1" "$r2")
        BRANCH_DEVID=$(hex_bytes_to_ascii "$r3" "$r4" "$r5" "$r6" "$r7" "$r8")
    fi

    if [ "$DPCD_IS_BRANCH" -eq 1 ] && [ "$BRANCH_OUI" != "00-00-00" ]; then
        DOCK_OUI="$BRANCH_OUI"
        DOCK_DEVID="$BRANCH_DEVID"
    elif [ "$SINK_OUI" != "00-00-00" ]; then
        DOCK_OUI="$SINK_OUI"
        DOCK_DEVID="$SINK_DEVID"
    elif [ "$BRANCH_OUI" != "00-00-00" ]; then
        DOCK_OUI="$BRANCH_OUI"
        DOCK_DEVID="$BRANCH_DEVID"
    else
        DOCK_OUI="00-00-00"
        DOCK_DEVID="${BRANCH_DEVID:-$SINK_DEVID}"
    fi

    # Select stable canonical dock key for self-learning & `sheng-dock-ctl set current`
    if [ -n "$USB_DOCK_MATCH_ID" ]; then
        DOCK_KEY="usb:${USB_DOCK_MATCH_ID}"
    elif [ -n "$USB_BILLBOARD_ID" ]; then
        DOCK_KEY="usb:${USB_BILLBOARD_ID}"
    elif [ -n "$USB_HUB_ID" ]; then
        DOCK_KEY="usb:${USB_HUB_ID}"
    elif [ "$DOCK_OUI" != "00-00-00" ] && [ -n "$DOCK_DEVID" ]; then
        DOCK_KEY="oui:${DOCK_OUI}/${DOCK_DEVID}"
    elif [ "$DOCK_OUI" != "00-00-00" ]; then
        DOCK_KEY="oui:${DOCK_OUI}"
    elif [ -n "$DOCK_DEVID" ]; then
        DOCK_KEY="devid:${DOCK_DEVID}"
    else
        DOCK_KEY="default"
    fi
}

# ---------------------------------------------------------------------------
# Layered Quirk Database Parser & Policy Resolver
# ---------------------------------------------------------------------------
apply_quirk_kv_tokens() {
    local tok k v
    for tok in "$@"; do
        case "$tok" in
            *=*)
                k="${tok%%=*}"
                v="${tok#*=}"
                case "$k" in
                    dsc) Q_DSC="$v" ;;
                    ssc) Q_SSC="$v" ;;
                    sink_crc) Q_SINK_CRC="$v" ;;
                    max_rate_khz) Q_MAX_RATE_KHZ="$v" ;;
                    max_pclk_khz) Q_MAX_PCLK_KHZ="$v" ;;
                    usb3_quiesce) Q_USB3_QUIESCE="$v" ;;
                    cold_settle_s) Q_COLD_SETTLE_S="$v" ;;
                    hdcp) Q_HDCP="$v" ;;
                    connect_delay_ms) Q_CONNECT_DELAY_MS="$v" ;;
                    disconnect_delay_ms) Q_DISCONNECT_DELAY_MS="$v" ;;
                    force_multi_func) Q_FORCE_MULTI_FUNC="$v" ;;
                    name) Q_NAME="$v" ;;
                esac
                ;;
        esac
    done
}

# Check if rule match_key matches current dock at requested specificity tier (1..6)
quirk_key_matches_tier() {
    local mkey="$1" tier="$2"
    case "$tier" in
        1) [ "$mkey" = "default" ] && return 0 ;;
        2)
            if [ "$DOCK_OUI" != "00-00-00" ] && [ "$mkey" = "oui:${DOCK_OUI}" ]; then return 0; fi
            if [ "$BRANCH_OUI" != "00-00-00" ] && [ "$mkey" = "oui:${BRANCH_OUI}" ]; then return 0; fi
            if [ "$SINK_OUI" != "00-00-00" ] && [ "$mkey" = "oui:${SINK_OUI}" ]; then return 0; fi
            ;;
        3)
            if [ -n "$DOCK_DEVID" ] && [ "$mkey" = "devid:${DOCK_DEVID}" ]; then return 0; fi
            if [ -n "$BRANCH_DEVID" ] && [ "$mkey" = "devid:${BRANCH_DEVID}" ]; then return 0; fi
            if [ -n "$SINK_DEVID" ] && [ "$mkey" = "devid:${SINK_DEVID}" ]; then return 0; fi
            ;;
        4)
            if [ "$DOCK_OUI" != "00-00-00" ] && [ -n "$DOCK_DEVID" ] && [ "$mkey" = "oui:${DOCK_OUI}/${DOCK_DEVID}" ]; then return 0; fi
            if [ "$BRANCH_OUI" != "00-00-00" ] && [ -n "$BRANCH_DEVID" ] && [ "$mkey" = "oui:${BRANCH_OUI}/${BRANCH_DEVID}" ]; then return 0; fi
            if [ "$SINK_OUI" != "00-00-00" ] && [ -n "$SINK_DEVID" ] && [ "$mkey" = "oui:${SINK_OUI}/${SINK_DEVID}" ]; then return 0; fi
            ;;
        5)
            case "$mkey" in
                usb:*:\*)
                    local want_vid="${mkey#usb:}"
                    want_vid="${want_vid%:\*}"
                    local vp
                    for vp in $DOCK_USB_IDS; do
                        [ "${vp%%:*}" = "$want_vid" ] && return 0
                    done
                    ;;
            esac
            ;;
        6)
            case "$mkey" in
                usb:*:*)
                    local want_vp="${mkey#usb:}"
                    local vp
                    for vp in $DOCK_USB_IDS; do
                        [ "$vp" = "$want_vp" ] && return 0
                    done
                    ;;
            esac
            ;;
    esac
    return 1
}

apply_quirk_file() {
    local qfile="$1"
    local src_tag="$2"
    [ -r "$qfile" ] || return 0
    local tier line clean mkey rest
    for tier in 1 2 3 4 5 6; do
        while IFS= read -r line || [ -n "$line" ]; do
            clean="${line%%#*}"
            mkey=""
            rest=""
            read -r mkey rest <<EOF
$clean
EOF
            [ -z "$mkey" ] && continue
            if quirk_key_matches_tier "$mkey" "$tier"; then
                # shellcheck disable=SC2086
                apply_quirk_kv_tokens $rest
                Q_MATCHED_RULES="${Q_MATCHED_RULES:+$Q_MATCHED_RULES,}${src_tag}:${mkey}"
            fi
        done < "$qfile"
    done
}

resolve_dock_quirks() {
    Q_DSC="auto"
    Q_SSC="auto"
    Q_SINK_CRC="auto"
    Q_MAX_RATE_KHZ="auto"
    Q_MAX_PCLK_KHZ="auto"
    Q_USB3_QUIESCE="auto"
    Q_COLD_SETTLE_S=""
    Q_HDCP="auto"
    Q_CONNECT_DELAY_MS=""
    Q_DISCONNECT_DELAY_MS=""
    Q_FORCE_MULTI_FUNC="0"
    Q_NAME=""
    Q_MATCHED_RULES=""

    apply_quirk_file "$SYS_QUIRKS_FILE" "sys"
    if [ -r "$USER_QUIRKS_FILE" ]; then
        if [ ! -r "$SYS_QUIRKS_FILE" ] || ! cmp -s "$SYS_QUIRKS_FILE" "$USER_QUIRKS_FILE" 2>/dev/null; then
            apply_quirk_file "$USER_QUIRKS_FILE" "usr"
        fi
    fi
    apply_quirk_file "$LEARNED_QUIRKS_FILE" "lrn"

    # Resolve DSC / FEC policy
    EFF_DSC=0
    EFF_DSC_TRIAL=0
    case "$Q_DSC" in
        0|off|false)
            EFF_DSC=0
            ;;
        1|on|true)
            if [ "$DPCD_DSC_CAP" -eq 1 ]; then
                EFF_DSC=1
            fi
            ;;
        trial)
            if [ "$DPCD_DSC_CAP" -eq 1 ]; then
                EFF_DSC=1
                EFF_DSC_TRIAL=1
            fi
            ;;
        *)
            # Smart auto-negotiation:
            # Direct native DP displays (DPCD 0x0005 bit0 == 0) allow DSC by default;
            # DP-to-HDMI/VGA branch bridges (bit0 == 1) default to uncompressed stability.
            if [ "$DPCD_IS_BRANCH" -eq 0 ] && [ "$DPCD_DSC_CAP" -eq 1 ]; then
                EFF_DSC=1
            else
                EFF_DSC=0
            fi
            ;;
    esac
    EFF_FEC="$EFF_DSC"

    # SSC: keep 0 (N) unless explicitly forced to 1 (msm_drm sets DPCD 0107=00 unconditionally)
    case "$Q_SSC" in
        1|on|true) EFF_SSC=1 ;;
        *) EFF_SSC=0 ;;
    esac

    # Sink CRC: honor quirk override, else DPCD 0x0246 bit5 (TEST_CRC_SUPPORTED)
    case "$Q_SINK_CRC" in
        0|off|false) EFF_SINK_CRC=0 ;;
        1|on|true) EFF_SINK_CRC=1 ;;
        *) EFF_SINK_CRC="$DPCD_TEST_CRC_SUPPORTED" ;;
    esac

    # Link rate cap (STRICT discrete set {162000, 270000, 540000, 810000})
    if [ "$Q_MAX_RATE_KHZ" != "auto" ] && [ -n "$Q_MAX_RATE_KHZ" ]; then
        EFF_MAX_LCLK_KHZ=$(sanitize_lclk_khz "$Q_MAX_RATE_KHZ")
    else
        EFF_MAX_LCLK_KHZ=810000
    fi
    if [ "$DPCD_MAX_RATE_KHZ" -lt "$EFF_MAX_LCLK_KHZ" ]; then
        EXPECTED_MAX_RATE_KHZ="$DPCD_MAX_RATE_KHZ"
    else
        EXPECTED_MAX_RATE_KHZ="$EFF_MAX_LCLK_KHZ"
    fi
    EXPECTED_MAX_BW_CODE=$(rate_khz_to_bw_code "$EXPECTED_MAX_RATE_KHZ")

    # Active lane budget: min(sink DPCD 0002, live Type-C Pin C/D num_lanes)
    local host_lanes="$DP_NUM_LANES"
    case "$host_lanes" in
        1|2|4) ;;
        *) host_lanes="$DPCD_MAX_LANES" ;;
    esac
    if [ "$DPCD_MAX_LANES" -lt "$host_lanes" ]; then
        EXPECTED_LANES="$DPCD_MAX_LANES"
    else
        EXPECTED_LANES="$host_lanes"
    fi
    case "$EXPECTED_LANES" in
        1|2|4) ;;
        *) EXPECTED_LANES=2 ;;
    esac

    # Dynamic max_pclk_khz (widebus_mode=1): NEVER cap 4-lane direct cables to 2-lane 270MHz!
    case "$Q_MAX_PCLK_KHZ" in
        ''|auto|*[!0-9]*)
            EFF_MAX_PCLK_KHZ=$(compute_max_pclk_khz "$EXPECTED_MAX_RATE_KHZ" "$EXPECTED_LANES" "$EFF_DSC")
            ;;
        *)
            EFF_MAX_PCLK_KHZ="$Q_MAX_PCLK_KHZ"
            [ "$EFF_MAX_PCLK_KHZ" -gt 675000 ] && EFF_MAX_PCLK_KHZ=675000
            [ "$EFF_MAX_PCLK_KHZ" -lt 54000 ] && EFF_MAX_PCLK_KHZ=54000
            ;;
    esac

    case "$Q_USB3_QUIESCE" in
        0|off|false) EFF_USB3_QUIESCE=0 ;;
        *) EFF_USB3_QUIESCE=1 ;;
    esac

    case "$Q_COLD_SETTLE_S" in
        ''|*[!0-9]*)
            if [ "$DPCD_IS_BRANCH" -eq 0 ]; then
                EFF_COLD_SETTLE_S=4
            else
                EFF_COLD_SETTLE_S=7
            fi
            ;;
        *)
            EFF_COLD_SETTLE_S="$Q_COLD_SETTLE_S"
            [ "$EFF_COLD_SETTLE_S" -lt 2 ] && EFF_COLD_SETTLE_S=2
            [ "$EFF_COLD_SETTLE_S" -gt 15 ] && EFF_COLD_SETTLE_S=15
            ;;
    esac

    case "$Q_HDCP" in
        0|off|false) EFF_HDCP="0" ;;
        *) EFF_HDCP="auto" ;;
    esac

    case "$Q_CONNECT_DELAY_MS" in
        ''|*[!0-9]*) EFF_CONNECT_DELAY_MS=500 ;;
        *)
            EFF_CONNECT_DELAY_MS="$Q_CONNECT_DELAY_MS"
            [ "$EFF_CONNECT_DELAY_MS" -lt 150 ] && EFF_CONNECT_DELAY_MS=150
            [ "$EFF_CONNECT_DELAY_MS" -gt 5000 ] && EFF_CONNECT_DELAY_MS=5000
            ;;
    esac

    case "$Q_DISCONNECT_DELAY_MS" in
        ''|*[!0-9]*) EFF_DISCONNECT_DELAY_MS=0 ;;
        *)
            EFF_DISCONNECT_DELAY_MS="$Q_DISCONNECT_DELAY_MS"
            [ "$EFF_DISCONNECT_DELAY_MS" -gt 10000 ] && EFF_DISCONNECT_DELAY_MS=10000
            ;;
    esac

    case "$Q_FORCE_MULTI_FUNC" in
        1|on|true) EFF_FORCE_MULTI_FUNC=1 ;;
        *) EFF_FORCE_MULTI_FUNC=0 ;;
    esac

    if [ -n "$Q_NAME" ]; then
        DOCK_LABEL="$Q_NAME"
    elif [ "$DPCD_IS_BRANCH" -eq 0 ]; then
        DOCK_LABEL="Direct-DP-Display"
    else
        DOCK_LABEL="Generic-DP-Branch"
    fi
}

publish_dock_profile() {
    local ts
    ts=$(date +%s 2>/dev/null || echo 0)
    cat > "${DOCK_PROFILE_FILE}.tmp" <<EOF
DOCK_CONNECTED=$([ "$DP_ST" = "connected" ] && echo 1 || echo 0)
DOCK_KEY='${DOCK_KEY}'
DOCK_LABEL='${DOCK_LABEL}'
DOCK_OUI='${DOCK_OUI}'
DOCK_DEVID='${DOCK_DEVID}'
BRANCH_OUI='${BRANCH_OUI}'
BRANCH_DEVID='${BRANCH_DEVID}'
SINK_OUI='${SINK_OUI}'
SINK_DEVID='${SINK_DEVID}'
DOCK_USB_IDS='${DOCK_USB_IDS}'
DPCD_REV='${DPCD_REV_HEX}'
DPCD_MAX_BW_CODE=${DPCD_MAX_BW_CODE}
DPCD_MAX_RATE_KHZ=${DPCD_MAX_RATE_KHZ}
DPCD_MAX_LANES=${DPCD_MAX_LANES}
DPCD_IS_BRANCH=${DPCD_IS_BRANCH}
DPCD_DFP_TYPE=${DPCD_DFP_TYPE}
DPCD_0246_HEX='${DPCD_0246_HEX}'
DPCD_TEST_CRC_SUPPORTED=${DPCD_TEST_CRC_SUPPORTED}
DPCD_FEC_CAP=${DPCD_FEC_CAP}
DPCD_DSC_CAP=${DPCD_DSC_CAP}
DPCD_0206_HEX='${DPCD_0206_HEX}'
Q_MATCHED_RULES='${Q_MATCHED_RULES}'
EFF_DSC=${EFF_DSC}
EFF_FEC=${EFF_FEC}
EFF_DSC_TRIAL=${EFF_DSC_TRIAL}
DSC_TRIAL_ACTIVE=${DSC_TRIAL_ACTIVE}
EFF_SSC=${EFF_SSC}
EFF_SINK_CRC=${EFF_SINK_CRC}
EFF_MAX_LCLK_KHZ=${EFF_MAX_LCLK_KHZ}
EFF_MAX_PCLK_KHZ=${EFF_MAX_PCLK_KHZ}
EFF_USB3_QUIESCE=${EFF_USB3_QUIESCE}
EFF_COLD_SETTLE_S=${EFF_COLD_SETTLE_S}
EFF_HDCP='${EFF_HDCP}'
EFF_CONNECT_DELAY_MS=${EFF_CONNECT_DELAY_MS}
EFF_DISCONNECT_DELAY_MS=${EFF_DISCONNECT_DELAY_MS}
EFF_FORCE_MULTI_FUNC=${EFF_FORCE_MULTI_FUNC}
EXPECTED_MAX_RATE_KHZ=${EXPECTED_MAX_RATE_KHZ}
EXPECTED_MAX_BW_CODE=${EXPECTED_MAX_BW_CODE}
EXPECTED_LANES=${EXPECTED_LANES}
DP_STATE='${DP_STATE}'
DP_LINK_RATE=${DP_LINK_RATE}
DP_NUM_LANES=${DP_NUM_LANES}
DP_LANE_CNT=${DP_LANE_CNT}
DP_BW_CODE=${DP_BW_CODE}
DP_BPP=${DP_BPP}
DP_VLVL=${DP_VLVL}
DP_PLVL=${DP_PLVL}
DP_RES='${DP_RES}'
DP_L0_ERR=${DP_L0_ERR}
DP_L1_ERR=${DP_L1_ERR}
DP_L2_ERR=${DP_L2_ERR}
DP_L3_ERR=${DP_L3_ERR}
DP_LANE_LOCK_OK=${DP_LANE_LOCK_OK}
DP_CRC_SUMMARY='${DP_CRC_SUMMARY}'
UPDATED_TS=${ts}
EOF
    chmod 644 "${DOCK_PROFILE_FILE}.tmp" 2>/dev/null || true
    mv "${DOCK_PROFILE_FILE}.tmp" "$DOCK_PROFILE_FILE" 2>/dev/null || true
}

# Upsert a single key=val for a dock_key inside dock_learned_quirks.conf atomically
record_learned_quirk() {
    local target_key="$1"
    local kv_pair="$2"
    local note="${3:-}"
    [ -z "$target_key" ] && return 1
    local kv_k="${kv_pair%%=*}"
    mkdir -p "$STATE_DIR" 2>/dev/null || true

    local tmp="${LEARNED_QUIRKS_FILE}.tmp"
    local found=0 line clean mkey rest new_rest tok
    : > "$tmp"
    if [ -r "$LEARNED_QUIRKS_FILE" ]; then
        while IFS= read -r line || [ -n "$line" ]; do
            clean="${line%%#*}"
            mkey=""
            rest=""
            read -r mkey rest <<EOF
$clean
EOF
            if [ -z "$mkey" ]; then
                printf '%s\n' "$line" >> "$tmp"
                continue
            fi
            if [ "$mkey" = "$target_key" ]; then
                found=1
                new_rest=""
                for tok in $rest; do
                    case "$tok" in
                        "${kv_k}="*) continue ;;
                        *) new_rest="${new_rest:+$new_rest }$tok" ;;
                    esac
                done
                new_rest="${new_rest:+$new_rest }${kv_pair}"
                if [ -n "$note" ]; then
                    printf '%s %s # %s\n' "$target_key" "$new_rest" "$note" >> "$tmp"
                else
                    printf '%s %s\n' "$target_key" "$new_rest" >> "$tmp"
                fi
            else
                printf '%s\n' "$line" >> "$tmp"
            fi
        done < "$LEARNED_QUIRKS_FILE"
    else
        printf '# Auto-learned & sheng-dock-ctl per-dock overrides (highest precedence)\n' >> "$tmp"
    fi
    if [ "$found" -eq 0 ]; then
        if [ -n "$note" ]; then
            printf '%s %s # %s\n' "$target_key" "$kv_pair" "$note" >> "$tmp"
        else
            printf '%s %s\n' "$target_key" "$kv_pair" >> "$tmp"
        fi
    fi
    chmod 644 "$tmp" 2>/dev/null || true
    mv "$tmp" "$LEARNED_QUIRKS_FILE" 2>/dev/null || true
}

# Apply resolved kernel debugfs knobs safely (ALWAYS max_bw_code=30, widebus_mode=1).
apply_resolved_dp_knobs() {
    local override_lclk="${1:-$EFF_MAX_LCLK_KHZ}"
    local override_pclk="${2:-$EFF_MAX_PCLK_KHZ}"
    local override_dsc="${3:-$EFF_DSC}"
    local override_fec="${4:-$override_dsc}"
    override_lclk=$(sanitize_lclk_khz "$override_lclk")

    if open_dp_debugfs; then
        local dpdir="$DBG_MNT_ACTIVE/drm_dp"
        [ -w "$dpdir/dsc_feature_enable" ] && echo "$override_dsc" > "$dpdir/dsc_feature_enable" 2>/dev/null || true
        [ -w "$dpdir/fec_feature_enable" ] && echo "$override_fec" > "$dpdir/fec_feature_enable" 2>/dev/null || true
        [ -w "$dpdir/widebus_mode" ] && echo 1 > "$dpdir/widebus_mode" 2>/dev/null || true
        [ -w "$dpdir/ssc_enable" ] && echo "$EFF_SSC" > "$dpdir/ssc_enable" 2>/dev/null || true
        [ -w "$dpdir/max_pclk_khz" ] && echo "$override_pclk" > "$dpdir/max_pclk_khz" 2>/dev/null || true
        # ALWAYS keep max_bw_code=30 (validator, NOT clamp — prevents RBR-1Ln fallback trap)
        [ -w "$dpdir/max_bw_code" ] && echo 30 > "$dpdir/max_bw_code" 2>/dev/null || true
        [ -w "$dpdir/max_lclk_khz" ] && echo "$override_lclk" > "$dpdir/max_lclk_khz" 2>/dev/null || true
        [ -w "$dpdir/connect_notification_delay_ms" ] && echo "$EFF_CONNECT_DELAY_MS" > "$dpdir/connect_notification_delay_ms" 2>/dev/null || true
        [ -w "$dpdir/disconnect_delay_ms" ] && echo "$EFF_DISCONNECT_DELAY_MS" > "$dpdir/disconnect_delay_ms" 2>/dev/null || true
        [ -w "$dpdir/force_multi_func" ] && echo "$EFF_FORCE_MULTI_FUNC" > "$dpdir/force_multi_func" 2>/dev/null || true
        if [ "$EFF_HDCP" = "0" ] && [ -w "$dpdir/hdcp" ]; then
            echo 0 > "$dpdir/hdcp" 2>/dev/null || true
        fi
        close_dp_debugfs
    fi
}

# ---------------------------------------------------------------------------
# 4-Lane Aware DPCD Lane Lock & Symbol Error / Guarded Sink CRC Probes
# ---------------------------------------------------------------------------
# Check DPCD 0x0202 (Lanes 0/1), 0x0203 (Lanes 2/3 when 4Ln), and 0x0204 (INTERLANE_ALIGN_DONE).
check_dpcd_lane_lock() {
    local b202="$1" b203="$2" b204="$3" lanes="${4:-2}"
    DP_LANE_LOCK_OK=1
    [ -z "$b202" ] || [ -z "$b204" ] && return 0
    local d202 d203 d204
    d202=$(hex_byte_to_dec "$b202")
    d204=$(hex_byte_to_dec "$b204")
    if [ $((d204 & 1)) -eq 0 ]; then
        DP_LANE_LOCK_OK=0
        return 0
    fi
    if [ "$lanes" -ge 4 ]; then
        if [ $((d202 & 119)) -ne 119 ]; then
            DP_LANE_LOCK_OK=0
            return 0
        fi
        if [ -n "$b203" ]; then
            d203=$(hex_byte_to_dec "$b203")
            if [ $((d203 & 119)) -ne 119 ]; then
                DP_LANE_LOCK_OK=0
            fi
        fi
    elif [ "$lanes" -ge 2 ]; then
        if [ $((d202 & 119)) -ne 119 ]; then
            DP_LANE_LOCK_OK=0
        fi
    else
        if [ $((d202 & 7)) -ne 7 ]; then
            DP_LANE_LOCK_OK=0
        fi
    fi
}

decode_lane_sym_err() {
    local bl="$1" bh="$2"
    local dl dh
    dl=$(hex_byte_to_dec "${bl:-00}")
    dh=$(hex_byte_to_dec "${bh:-00}")
    if [ $((dh & 128)) -ne 0 ]; then
        echo $(( ((dh & 127) << 8) | dl ))
    else
        echo 0
    fi
}

update_max_lane_err() {
    local m="$DP_L0_ERR"
    [ "$DP_L1_ERR" -gt "$m" ] && m="$DP_L1_ERR"
    [ "$DP_L2_ERR" -gt "$m" ] && m="$DP_L2_ERR"
    [ "$DP_L3_ERR" -gt "$m" ] && m="$DP_L3_ERR"
    DP_MAX_LANE_ERR="$m"
}

# Lightweight read-only steady-state probe: reads ONLY dp_debug + DPCD 0202..0204 + 0210..0217.
# Zero DPCD writes, zero drm_dp/crc touches, debugfs always unmounted before sleep.
probe_dp_lane_errors_light() {
    DP_L0_ERR=0; DP_L1_ERR=0; DP_L2_ERR=0; DP_L3_ERR=0; DP_MAX_LANE_ERR=0
    DP_LANE_LOCK_OK=1

    read_dp_status
    [ "$DP_ST" = "connected" ] || return 1
    read_dp_debug_snapshot || return 1
    if [ -z "$DP_STATE" ] || [ "$DP_STATE" = "0x0" ] || [ "$DP_RES" = "0x0@0Hz" ] || [ "$DP_BPP" -le 0 ]; then
        return 1
    fi

    local clear_offs="0210 0211 0212 0213"
    [ "$DP_LANE_CNT" -ge 4 ] && clear_offs="0210 0211 0212 0213 0214 0215 0216 0217"

    if open_dp_debugfs; then
        read_dp_status
        if [ "$DP_ST" = "connected" ] && [ -w "$DBG_MNT_ACTIVE/drm_dp/dpcd" ]; then
            for _off in $clear_offs; do
                dpcd_read_byte_mounted "$DBG_MNT_ACTIVE/drm_dp/dpcd" "$_off" >/dev/null || true
            done
        fi
        close_dp_debugfs
    fi

    sleep "${DP_PROBE_SLEEP_LIGHT:-0.5}"

    read_dp_status
    [ "$DP_ST" = "connected" ] || return 1
    local raw_dbg="" b202="" b203="" b204="" b210="" b211="" b212="" b213="" b214="" b215="" b216="" b217=""
    if open_dp_debugfs; then
        local dpdir="$DBG_MNT_ACTIVE/drm_dp"
        read_dp_status
        raw_dbg=$(cat "$dpdir/dp_debug" 2>/dev/null || true)
        parse_dp_debug_text "$raw_dbg"
        if [ "$DP_ST" = "connected" ] && [ -n "$DP_STATE" ] && [ "$DP_STATE" != "0x0" ] && \
           [ "$DP_RES" != "0x0@0Hz" ] && [ "$DP_BPP" -gt 0 ] && [ -w "$dpdir/dpcd" ]; then
            b202=$(dpcd_read_byte_mounted "$dpdir/dpcd" 0202 || true)
            [ "$DP_LANE_CNT" -ge 4 ] && b203=$(dpcd_read_byte_mounted "$dpdir/dpcd" 0203 || true)
            b204=$(dpcd_read_byte_mounted "$dpdir/dpcd" 0204 || true)
            b210=$(dpcd_read_byte_mounted "$dpdir/dpcd" 0210 || true)
            b211=$(dpcd_read_byte_mounted "$dpdir/dpcd" 0211 || true)
            b212=$(dpcd_read_byte_mounted "$dpdir/dpcd" 0212 || true)
            b213=$(dpcd_read_byte_mounted "$dpdir/dpcd" 0213 || true)
            if [ "$DP_LANE_CNT" -ge 4 ]; then
                b214=$(dpcd_read_byte_mounted "$dpdir/dpcd" 0214 || true)
                b215=$(dpcd_read_byte_mounted "$dpdir/dpcd" 0215 || true)
                b216=$(dpcd_read_byte_mounted "$dpdir/dpcd" 0216 || true)
                b217=$(dpcd_read_byte_mounted "$dpdir/dpcd" 0217 || true)
            fi
        fi
        close_dp_debugfs
    fi

    [ -z "$b211" ] && return 1
    check_dpcd_lane_lock "$b202" "$b203" "$b204" "$DP_LANE_CNT"
    DP_L0_ERR=$(decode_lane_sym_err "$b210" "$b211")
    DP_L1_ERR=$(decode_lane_sym_err "$b212" "$b213")
    if [ "$DP_LANE_CNT" -ge 4 ]; then
        DP_L2_ERR=$(decode_lane_sym_err "$b214" "$b215")
        DP_L3_ERR=$(decode_lane_sym_err "$b216" "$b217")
    fi
    update_max_lane_err
    return 0
}

# Strictly guarded Sink FRAME_CRC + DPCD 0202/0203/0204/0210..0217 health probe.
# Respects EFF_SINK_CRC (DPCD 0x0246 bit5 == 0 or quirk sink_crc=0 -> skips DP_SINK_ZERO cleanly).
probe_dp_sink_health() {
    DP_SINK_ZERO=0
    DP_CRC_OK=1
    DP_LANE_LOCK_OK=1
    DP_L0_ERR=0; DP_L1_ERR=0; DP_L2_ERR=0; DP_L3_ERR=0; DP_MAX_LANE_ERR=0
    DP_CRC_SUMMARY=""

    read_dp_status
    [ "$DP_ST" = "connected" ] || return 1
    read_dp_debug_snapshot || return 1
    if [ -z "$DP_STATE" ] || [ "$DP_STATE" = "0x0" ] || [ "$DP_RES" = "0x0@0Hz" ] || [ "$DP_BPP" -le 0 ]; then
        return 1
    fi

    local clear_offs="0210 0211 0212 0213"
    [ "$DP_LANE_CNT" -ge 4 ] && clear_offs="0210 0211 0212 0213 0214 0215 0216 0217"

    if open_dp_debugfs; then
        read_dp_status
        if [ "$DP_ST" = "connected" ] && [ -w "$DBG_MNT_ACTIVE/drm_dp/dpcd" ]; then
            for _off in $clear_offs; do
                dpcd_read_byte_mounted "$DBG_MNT_ACTIVE/drm_dp/dpcd" "$_off" >/dev/null || true
            done
        fi
        close_dp_debugfs
    fi

    sleep "${DP_PROBE_SLEEP_CRC:-0.6}"

    read_dp_status
    [ "$DP_ST" = "connected" ] || return 1
    local raw_dbg="" raw_crc="" b202="" b203="" b204=""
    local b210="" b211="" b212="" b213="" b214="" b215="" b216="" b217=""
    if open_dp_debugfs; then
        local dpdir="$DBG_MNT_ACTIVE/drm_dp"
        read_dp_status
        raw_dbg=$(cat "$dpdir/dp_debug" 2>/dev/null || true)
        parse_dp_debug_text "$raw_dbg"
        if [ "$DP_ST" = "connected" ] && [ -n "$DP_STATE" ] && [ "$DP_STATE" != "0x0" ] && \
           [ "$DP_RES" != "0x0@0Hz" ] && [ "$DP_BPP" -gt 0 ]; then
            if [ -w "$dpdir/dpcd" ]; then
                b202=$(dpcd_read_byte_mounted "$dpdir/dpcd" 0202 || true)
                [ "$DP_LANE_CNT" -ge 4 ] && b203=$(dpcd_read_byte_mounted "$dpdir/dpcd" 0203 || true)
                b204=$(dpcd_read_byte_mounted "$dpdir/dpcd" 0204 || true)
                b210=$(dpcd_read_byte_mounted "$dpdir/dpcd" 0210 || true)
                b211=$(dpcd_read_byte_mounted "$dpdir/dpcd" 0211 || true)
                b212=$(dpcd_read_byte_mounted "$dpdir/dpcd" 0212 || true)
                b213=$(dpcd_read_byte_mounted "$dpdir/dpcd" 0213 || true)
                if [ "$DP_LANE_CNT" -ge 4 ]; then
                    b214=$(dpcd_read_byte_mounted "$dpdir/dpcd" 0214 || true)
                    b215=$(dpcd_read_byte_mounted "$dpdir/dpcd" 0215 || true)
                    b216=$(dpcd_read_byte_mounted "$dpdir/dpcd" 0216 || true)
                    b217=$(dpcd_read_byte_mounted "$dpdir/dpcd" 0217 || true)
                fi
            fi
            # Strictly guarded read: active clocked stream verified right above
            raw_crc=$(cat "$dpdir/crc" 2>/dev/null || true)
        fi
        close_dp_debugfs
    fi

    check_dpcd_lane_lock "$b202" "$b203" "$b204" "$DP_LANE_CNT"
    DP_L0_ERR=$(decode_lane_sym_err "$b210" "$b211")
    DP_L1_ERR=$(decode_lane_sym_err "$b212" "$b213")
    if [ "$DP_LANE_CNT" -ge 4 ]; then
        DP_L2_ERR=$(decode_lane_sym_err "$b214" "$b215")
        DP_L3_ERR=$(decode_lane_sym_err "$b216" "$b217")
    fi
    update_max_lane_err

    local err_str="L0err=${DP_L0_ERR} L1err=${DP_L1_ERR}"
    local lock_str="lock=${b202:-?}/${b204:-?}"
    if [ "$DP_LANE_CNT" -ge 4 ]; then
        err_str="${err_str} L2err=${DP_L2_ERR} L3err=${DP_L3_ERR}"
        lock_str="lock=${b202:-?}/${b203:-?}/${b204:-?}"
    fi

    # Parse Source MISR40 & Sink CRC if available
    local sr="" dr="" sg="" dg="" sb="" db=""
    if [ -n "$raw_crc" ]; then
        read -r _ sr dr <<EOF
$(printf '%s\n' "$raw_crc" | awk '/^CRC_R:/ {print $1, $2, $3; exit}')
EOF
        read -r _ sg dg <<EOF
$(printf '%s\n' "$raw_crc" | awk '/^CRC_G:/ {print $1, $2, $3; exit}')
EOF
        read -r _ sb db <<EOF
$(printf '%s\n' "$raw_crc" | awk '/^CRC_B:/ {print $1, $2, $3; exit}')
EOF
    fi

    # Bridge/sink without TEST_CRC_SUPPORTED (0246 bit5 == 0) or quirk sink_crc=0:
    # NEVER treat dr=dg=db=0000 as black screen; validate via lane lock + symbol errors + source MISR!
    if [ "$EFF_SINK_CRC" -eq 0 ]; then
        DP_SINK_ZERO=0
        DP_CRC_SUMMARY="src=${sr:-?}/${sg:-?}/${sb:-?} sink_crc=disabled(0246=${DPCD_0246_HEX}) ${err_str} ${lock_str}"
        if [ "$DP_LANE_LOCK_OK" -eq 1 ] && [ "$DP_MAX_LANE_ERR" -lt 64 ]; then
            DP_CRC_OK=1
        else
            DP_CRC_OK=0
        fi
        return 0
    fi

    DP_CRC_SUMMARY="R=${sr}/${dr} G=${sg}/${dg} B=${sb}/${db} ${err_str} ${lock_str}"
    if [ -z "$sr" ] || [ -z "$dr" ]; then
        return 1
    fi

    if [ "$dr" = "0000" ] && [ "$dg" = "0000" ] && [ "$db" = "0000" ]; then
        # Healthy all-zero matching black/static frame (source == sink == 0000) with locked clean lanes
        if [ "$sr" = "0000" ] && [ "$sg" = "0000" ] && [ "$sb" = "0000" ] && \
           [ "$DP_LANE_LOCK_OK" -eq 1 ] && [ "$DP_MAX_LANE_ERR" -lt 64 ]; then
            DP_SINK_ZERO=0
            DP_CRC_OK=1
            DP_CRC_SUMMARY="${DP_CRC_SUMMARY} (zero_frame_clean)"
            return 0
        fi
        # Branch bridges (e.g. Realtek 00-E0-4C) do not report Sink FRAME_CRC in 30bpp/10-bit
        # TMDS mode (dr=dg=db=0000 despite live picture & L0err=0 L1err=0 lock=77/01): never
        # false-trigger destructive link stepdown when lanes are 100% locked with zero symbol errors.
        if [ "$DPCD_IS_BRANCH" -eq 1 ] && [ "$DP_BPP" -eq 30 ] && \
           [ "$DP_LANE_LOCK_OK" -eq 1 ] && [ "$DP_MAX_LANE_ERR" -eq 0 ]; then
            DP_SINK_ZERO=0
            DP_CRC_OK=1
            DP_CRC_SUMMARY="${DP_CRC_SUMMARY} (branch_30bpp_clean_lock)"
            return 0
        fi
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

is_sink_black_confirmed() {
    local grace_zero_err="${1:-0}"
    local bad=0 s=1 need=2 delay="${DP_CONFIRM_DELAY_FAST:-0.6}"
    LAST_L0_ERR=0
    LAST_L1_ERR=0
    LAST_MAX_ERR=0
    LAST_CRC_SUMMARY=""
    while [ "$s" -le 4 ]; do
        if ! probe_dp_sink_health; then
            return 1
        fi
        LAST_L0_ERR="$DP_L0_ERR"
        LAST_L1_ERR="$DP_L1_ERR"
        LAST_MAX_ERR="$DP_MAX_LANE_ERR"
        LAST_CRC_SUMMARY="$DP_CRC_SUMMARY"
        if [ "$DP_LANE_LOCK_OK" -eq 0 ]; then
            bad=$((bad + 1))
            need=2
            delay="${DP_CONFIRM_DELAY_FAST:-0.6}"
        elif [ "$EFF_SINK_CRC" -eq 1 ] && [ "$DP_SINK_ZERO" -eq 1 ]; then
            bad=$((bad + 1))
            if [ "$grace_zero_err" -eq 1 ] && [ "$DP_MAX_LANE_ERR" -lt 16 ]; then
                [ "$need" -lt 4 ] && need=4
                delay="${DP_CONFIRM_DELAY_GRACE:-1.5}"
            elif [ "$DP_MAX_LANE_ERR" -lt 16 ]; then
                need=2
                delay="${DP_CONFIRM_DELAY_MED:-1.0}"
            else
                need=2
                delay="${DP_CONFIRM_DELAY_FAST:-0.6}"
            fi
        elif [ "$DP_MAX_LANE_ERR" -ge 256 ]; then
            bad=$((bad + 1))
            need=2
            delay="${DP_CONFIRM_DELAY_FAST:-0.6}"
        else
            return 1
        fi
        if [ "$bad" -ge "$need" ]; then
            return 0
        fi
        sleep "$delay"
        s=$((s + 1))
    done
    [ "$bad" -ge "$need" ]
}

# Clean DP retrain with explicit discrete max_lclk_khz & dynamic widebus max_pclk_khz.
retrain_dp_with_lclk() {
    local target_lclk
    target_lclk=$(sanitize_lclk_khz "$1")
    local target_bw="${2:-0}"
    local target_dsc="${3:-$EFF_DSC}"
    local target_pclk
    if [ -n "${4:-}" ]; then
        target_pclk="$4"
    else
        target_pclk=$(compute_max_pclk_khz "$target_lclk" "$EXPECTED_LANES" "$target_dsc")
    fi

    touch "$STABILIZING_FLAG" 2>/dev/null || true
    pause_batterysecret_for_dp
    quiesce_usb3_before_retrain

    if open_dp_debugfs; then
        local dpdir="$DBG_MNT_ACTIVE/drm_dp"
        [ -w "$dpdir/dsc_feature_enable" ] && echo "$target_dsc" > "$dpdir/dsc_feature_enable" 2>/dev/null || true
        [ -w "$dpdir/fec_feature_enable" ] && echo "$target_dsc" > "$dpdir/fec_feature_enable" 2>/dev/null || true
        [ -w "$dpdir/widebus_mode" ] && echo 1 > "$dpdir/widebus_mode" 2>/dev/null || true
        [ -w "$dpdir/ssc_enable" ] && echo "$EFF_SSC" > "$dpdir/ssc_enable" 2>/dev/null || true
        [ -w "$dpdir/max_pclk_khz" ] && echo "$target_pclk" > "$dpdir/max_pclk_khz" 2>/dev/null || true
        # ALWAYS keep max_bw_code=30 (prevents RBR-1Ln fallback)
        [ -w "$dpdir/max_bw_code" ] && echo 30 > "$dpdir/max_bw_code" 2>/dev/null || true
        [ -w "$dpdir/max_lclk_khz" ] && echo "$target_lclk" > "$dpdir/max_lclk_khz" 2>/dev/null || true
        [ -w "$dpdir/lane_count" ] && echo 0 > "$dpdir/lane_count" 2>/dev/null || true
        [ -w "$dpdir/hpd" ] && echo 0 > "$dpdir/hpd" 2>/dev/null || true
        close_dp_debugfs
    fi
    sleep "${DP_RETRAIN_HPD_OFF_SLEEP:-3}"
    if open_dp_debugfs; then
        local dpdir="$DBG_MNT_ACTIVE/drm_dp"
        [ -w "$dpdir/link_bw_code" ] && echo "$target_bw" > "$dpdir/link_bw_code" 2>/dev/null || true
        [ -w "$dpdir/hpd" ] && echo 1 > "$dpdir/hpd" 2>/dev/null || true
        close_dp_debugfs
    fi

    local _w=0
    sleep "${DP_RETRAIN_SETTLE_STEP:-2}"
    enable_idle_usb3_autosuspend 500
    sleep "${DP_RETRAIN_SETTLE_STEP:-2}"
    enable_idle_usb3_autosuspend 500
    while [ "$_w" -lt "${DP_RETRAIN_POLL_ITERS:-10}" ]; do
        read_dp_status
        if [ "$DP_ST" = "connected" ] && read_dp_debug_snapshot; then
            if [ -n "$DP_RES" ] && [ "$DP_RES" != "0x0@0Hz" ] && [ "$DP_BPP" -gt 0 ]; then
                break
            fi
        fi
        sleep "${DP_RETRAIN_POLL_SLEEP:-1}"
        enable_idle_usb3_autosuspend 500
        _w=$((_w + 1))
    done
    sleep "${DP_RETRAIN_POLL_SLEEP:-1}"
    if [ "$IN_RECOVERY_LADDER" -eq 0 ]; then
        rm -f "$STABILIZING_FLAG" 2>/dev/null || true
    fi
}

retrain_dp_link_once() {
    retrain_dp_with_lclk "$EXPECTED_MAX_RATE_KHZ" "${1:-0}" "$EFF_DSC" "$EFF_MAX_PCLK_KHZ"
}

post_dp_fallback_notice() {
    local msg="$1"
    if [ "${SHENG_DP_GUARD_SOURCE_ONLY:-0}" = "1" ]; then
        return 0
    fi
    cmd notification post -t "外接显示通道保护" sheng_dp_link_warn "$msg" >/dev/null 2>&1 || true
}

verify_recovered_link() {
    local max_err="${1:-64}"
    local attempt=1
    local clean_mismatch=0
    local zero_wait=0
    while [ "$attempt" -le 4 ]; do
        if ! probe_dp_sink_health; then
            return 1
        fi
        if [ "$DP_LANE_LOCK_OK" -eq 0 ] || [ "$DP_MAX_LANE_ERR" -ge "$max_err" ]; then
            return 1
        fi
        # No-Sink-CRC bridge: locked lanes + low symbol errors is sufficient
        if [ "$EFF_SINK_CRC" -eq 0 ]; then
            return 0
        fi
        if [ "$DP_SINK_ZERO" -eq 0 ]; then
            if [ "$DP_CRC_OK" -eq 1 ]; then
                return 0
            fi
            if [ "$DP_MAX_LANE_ERR" -lt 16 ]; then
                clean_mismatch=$((clean_mismatch + 1))
                if [ "$clean_mismatch" -ge 2 ]; then
                    return 0
                fi
                sleep "${DP_VERIFY_SLEEP:-0.5}"
                attempt=$((attempt + 1))
                continue
            fi
            return 1
        fi
        if [ "$DP_MAX_LANE_ERR" -lt 16 ] && [ "$zero_wait" -lt 2 ]; then
            zero_wait=$((zero_wait + 1))
            sleep "${DP_VERIFY_ZERO_SLEEP:-1.5}"
            attempt=$((attempt + 1))
            continue
        fi
        return 1
    done
    return 1
}

# Self-learning DSC failure rollback: records dsc=0 in dock_learned_quirks.conf and retrains uncompressed.
handle_dsc_trial_failure() {
    local reason="${1:-unstable}"
    local key="${DSC_TRIAL_KEY:-$DOCK_KEY}"
    local dt
    dt=$(date '+%Y-%m-%d' 2>/dev/null || echo "learned")
    DSC_TRIAL_ACTIVE=0
    DSC_TRIAL_START_SEC=0
    EFF_DSC=0
    EFF_FEC=0
    EFF_DSC_TRIAL=0
    EFF_MAX_PCLK_KHZ=$(compute_max_pclk_khz "$EXPECTED_MAX_RATE_KHZ" "$EXPECTED_LANES" 0)
    record_learned_quirk "$key" "dsc=0" "auto_learned_dsc_fail:${reason}:${dt}"
    log_i "DSC_SELF_LEARN: recorded ${key} dsc=0 (reason=${reason}) -> rolling back to uncompressed max_pclk_khz=${EFF_MAX_PCLK_KHZ}"
    post_dp_fallback_notice "检测到拓展坞 (${DOCK_LABEL}) 开启 DSC 后异常 (${reason})，已自动记录黑名单并切回无压缩模式"
    apply_resolved_dp_knobs "$EXPECTED_MAX_RATE_KHZ" "$EFF_MAX_PCLK_KHZ" 0 0
    if is_typec_plugged; then
        retrain_dp_with_lclk "$EXPECTED_MAX_RATE_KHZ" 0 0 "$EFF_MAX_PCLK_KHZ"
        sync_mcfr_for_dp_power 1
    fi
    publish_dock_profile
}

handle_dsc_trial_success() {
    local key="${DSC_TRIAL_KEY:-$DOCK_KEY}"
    local dt
    dt=$(date '+%Y-%m-%d' 2>/dev/null || echo "learned")
    DSC_TRIAL_ACTIVE=0
    DSC_TRIAL_START_SEC=0
    EFF_DSC_TRIAL=0
    record_learned_quirk "$key" "dsc=1" "auto_learned_dsc_pass:${dt}"
    log_i "DSC_SELF_LEARN: DSC trial passed cleanly on ${key} -> persisted dsc=1 in dock_learned_quirks.conf"
    publish_dock_profile
}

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

# Dynamic RX-reset & promotion ladder respecting sink's EXPECTED_MAX_RATE_KHZ and EXPECTED_LANES.
try_hbr_rx_reset_and_promote() {
    local bad_lane="$1" l0="$2" l1="$3"
    local reset_lclk=270000
    [ "$EXPECTED_MAX_RATE_KHZ" -lt 270000 ] && reset_lclk="$EXPECTED_MAX_RATE_KHZ"
    local reset_bw
    reset_bw=$(rate_khz_to_bw_code "$reset_lclk")

    retrain_dp_with_lclk "$reset_lclk" 0 0
    sync_mcfr_for_dp_power 1
    enable_idle_usb3_autosuspend 500
    if read_dp_debug_snapshot && [ "$DP_BW_CODE" -eq "$reset_bw" ] && [ "$DP_LANE_CNT" -ge "$EXPECTED_LANES" ] && \
       verify_recovered_link 64; then
        local hbr_res="$DP_RES" hbr_crc="$DP_CRC_SUMMARY"
        local hbr_max_err="$DP_MAX_LANE_ERR"
        log_i "BLACK_SCREEN_GUARD: ${reset_lclk}kHz RX reset healthy res=$hbr_res ($hbr_crc)"

        # Promote cleanly up to sink's actual max rate (810k for HBR3, 540k for DP 1.2 HBR2)
        if [ "$hbr_max_err" -lt 16 ] && [ "$EXPECTED_MAX_RATE_KHZ" -gt "$reset_lclk" ]; then
            local promo_bw
            promo_bw=$(rate_khz_to_bw_code "$EXPECTED_MAX_RATE_KHZ")
            retrain_dp_with_lclk "$EXPECTED_MAX_RATE_KHZ" 0 0
            sync_mcfr_for_dp_power 1
            enable_idle_usb3_autosuspend 500
            if read_dp_debug_snapshot && [ "$DP_BW_CODE" -eq "$promo_bw" ] && [ "$DP_LANE_CNT" -ge "$EXPECTED_LANES" ] && \
               verify_recovered_link 64; then
                rm -f "$DP_FAULT_FILE" 2>/dev/null || true
                LAST_RECOVERY_EPOCH=$(date +%s 2>/dev/null || echo 0)
                log_i "BLACK_SCREEN_GUARD: ${EXPECTED_MAX_RATE_KHZ}kHz restored cleanly after RX reset res=$DP_RES v=$DP_VLVL p=$DP_PLVL ($DP_CRC_SUMMARY)"
                return 0
            fi

            # Intermediate HBR2 540000kHz tier when sink was HBR3
            PLUG_STEPDOWN_LOCKED=1
            if [ "$EXPECTED_MAX_RATE_KHZ" -gt 540000 ]; then
                retrain_dp_with_lclk 540000 0 0
                sync_mcfr_for_dp_power 1
                enable_idle_usb3_autosuspend 500
                if read_dp_debug_snapshot && [ "$DP_BW_CODE" -eq 20 ] && [ "$DP_LANE_CNT" -ge "$EXPECTED_LANES" ] && \
                   verify_recovered_link 64; then
                    rm -f "$DP_FAULT_FILE" 2>/dev/null || true
                    log_i "BLACK_SCREEN_GUARD: recovered at HBR2 540000kHz res=$DP_RES ($DP_CRC_SUMMARY)"
                    post_dp_fallback_notice "检测到 ${bad_lane} 8.1G 误码过高，已自动切至 ${DP_RES} 确保显示正常；翻面或插紧 Type-C 可恢复满速"
                    return 0
                fi
            fi

            # Return to proven clean HBR 270000kHz
            retrain_dp_with_lclk "$reset_lclk" 0 0
            sync_mcfr_for_dp_power 1
            enable_idle_usb3_autosuspend 500
            if read_dp_debug_snapshot && [ "$DP_BW_CODE" -eq "$reset_bw" ] && [ "$DP_LANE_CNT" -ge "$EXPECTED_LANES" ] && \
               verify_recovered_link 64; then
                rm -f "$DP_FAULT_FILE" 2>/dev/null || true
                log_i "BLACK_SCREEN_GUARD: recovered at ${reset_lclk}kHz res=$DP_RES ($DP_CRC_SUMMARY)"
                post_dp_fallback_notice "检测到 ${bad_lane} 高频误码 (L0=${l0}/L1=${l1})，已切至 ${DP_RES} 24bpp 确保显示正常"
                return 0
            fi
        else
            PLUG_STEPDOWN_LOCKED=1
            rm -f "$DP_FAULT_FILE" 2>/dev/null || true
            log_i "BLACK_SCREEN_GUARD: recovered at ${reset_lclk}kHz res=$hbr_res ($hbr_crc)"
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

    # If DSC was active (trial or direct-DP auto), self-learn blacklist & try uncompressed first!
    if [ "$DSC_TRIAL_ACTIVE" -eq 1 ] || [ "$EFF_DSC" -eq 1 ]; then
        handle_dsc_trial_failure "black_screen_or_symerr"
        if read_dp_debug_snapshot && verify_recovered_link 64; then
            rm -f "$DP_FAULT_FILE" 2>/dev/null || true
            return 0
        fi
    fi

    local bad_lane="Type-C 通道"
    if [ "$l0" -ge 256 ] && [ "$l1" -lt 256 ]; then
        bad_lane="Lane 0"
    elif [ "$l1" -ge 256 ] && [ "$l0" -lt 256 ]; then
        bad_lane="Lane 1"
    elif [ "$l0" -ge 256 ] && [ "$l1" -ge 256 ]; then
        bad_lane="Lane 0/1"
    fi

    read_typec_power_diag
    log_i "BLACK_SCREEN_GUARD: confirmed link fault ($summary; $TYPEC_DIAG) -> protecting Display 0 and running bounded RX-reset recovery ladder (count=$((PLUG_RECOVERY_COUNT + 1))/$MAX_RECOVERIES_PER_PLUG)"
    IN_RECOVERY_LADDER=1
    touch "$STABILIZING_FLAG" 2>/dev/null || true
    touch "$DP_FAULT_FILE" 2>/dev/null || true
    cmd display power-reset 0 >/dev/null 2>&1 || true
    PLUG_RETRAIN_DONE=1
    PLUG_RECOVERY_COUNT=$((PLUG_RECOVERY_COUNT + 1))
    LAST_RECOVERY_EPOCH=$(date +%s 2>/dev/null || echo 0)

    local rc=1 unbound_for_retry=0
    if [ "$DP_LINK_RATE" -gt 270000 ]; then
        if try_hbr_rx_reset_and_promote "$bad_lane" "$l0" "$l1"; then
            rc=0
        elif [ -e "$USB2_HUB_DRV/2-0:1.0" ] && unbind_idle_usb2_hub_cleanly "hbr_reset_retry"; then
            unbound_for_retry=1
            sleep "${DP_RETRAIN_POLL_SLEEP:-1}"
            if try_hbr_rx_reset_and_promote "$bad_lane" "$l0" "$l1"; then
                rc=0
            fi
        fi
    fi

    # Rock-bottom failsafe RBR 1.62 Gbps
    if [ "$rc" -ne 0 ]; then
        PLUG_STEPDOWN_LOCKED=1
        retrain_dp_with_lclk 162000 0 0
        sync_mcfr_for_dp_power 1
        if [ "$unbound_for_retry" -eq 1 ]; then
            rebind_usb2_hub_if_unbound "restore eth0 in U3 after RBR fallback"
            sleep "${DP_RETRAIN_SETTLE_STEP:-2}"
            enable_idle_usb3_autosuspend 500
            sleep "${DP_RETRAIN_POLL_SLEEP:-1}"
        fi
        enable_idle_usb3_autosuspend 500
        if read_dp_debug_snapshot && verify_recovered_link 64; then
            rm -f "$DP_FAULT_FILE" 2>/dev/null || true
            read_typec_power_diag
            local cc_val=""
            [ -r /sys/class/qcom-battery/cc_orientation ] && read -r cc_val < /sys/class/qcom-battery/cc_orientation 2>/dev/null || true
            : "${cc_val:=?}"
            log_i "BLACK_SCREEN_GUARD: recovered at RBR 162000kHz res=$DP_RES ($DP_CRC_SUMMARY; $TYPEC_DIAG)"
            post_dp_fallback_notice "检测到 ${bad_lane} 高频衰减 (L0=${l0}/L1=${l1}, CC${cc_val})，已降速至 ${DP_RES} 保底显示；请理顺/重插拓展坞 Type-C 尾线"
            rc=0
        else
            log_i "BLACK_SCREEN_GUARD: fallback still unhealthy (${DP_CRC_SUMMARY:-unknown}); keeping dp_link_fault active so Display 0 stays ON"
            post_dp_fallback_notice "外接显示信号异常 (${bad_lane})，已保持平板屏幕常亮；请将拓展坞 Type-C 插头翻面 180° 或重新插紧"
            rc=1
        fi
    fi

    IN_RECOVERY_LADDER=0
    rm -f "$STABILIZING_FLAG" 2>/dev/null || true
    publish_dock_profile
    return "$rc"
}

# Reset to dock-agnostic full-capability defaults on physical unplug (NEVER leave 2Ln 270MHz cap for next 4Ln cable!)
reset_link_bw_auto() {
    rm -f "$DP_FAULT_FILE" 2>/dev/null || true
    DSC_TRIAL_ACTIVE=0
    DSC_TRIAL_START_SEC=0
    DSC_TRIAL_KEY=""
    if open_dp_debugfs; then
        local dpdir="$DBG_MNT_ACTIVE/drm_dp"
        [ -w "$dpdir/dsc_feature_enable" ] && echo 0 > "$dpdir/dsc_feature_enable" 2>/dev/null || true
        [ -w "$dpdir/fec_feature_enable" ] && echo 0 > "$dpdir/fec_feature_enable" 2>/dev/null || true
        [ -w "$dpdir/widebus_mode" ] && echo 1 > "$dpdir/widebus_mode" 2>/dev/null || true
        [ -w "$dpdir/ssc_enable" ] && echo 0 > "$dpdir/ssc_enable" 2>/dev/null || true
        [ -w "$dpdir/max_pclk_khz" ] && echo 675000 > "$dpdir/max_pclk_khz" 2>/dev/null || true
        [ -w "$dpdir/max_lclk_khz" ] && echo 810000 > "$dpdir/max_lclk_khz" 2>/dev/null || true
        [ -w "$dpdir/max_bw_code" ] && echo 30 > "$dpdir/max_bw_code" 2>/dev/null || true
        [ -w "$dpdir/link_bw_code" ] && echo 0 > "$dpdir/link_bw_code" 2>/dev/null || true
        [ -w "$dpdir/lane_count" ] && echo 0 > "$dpdir/lane_count" 2>/dev/null || true
        [ -w "$dpdir/connect_notification_delay_ms" ] && echo 500 > "$dpdir/connect_notification_delay_ms" 2>/dev/null || true
        [ -w "$dpdir/disconnect_delay_ms" ] && echo 0 > "$dpdir/disconnect_delay_ms" 2>/dev/null || true
        [ -w "$dpdir/force_multi_func" ] && echo 0 > "$dpdir/force_multi_func" 2>/dev/null || true
        close_dp_debugfs
    fi
}

# Dynamic degradation detector: compares live lanes & bw_code against sink's actual DPCD caps!
# DP 1.2 HBR2-only (bw=20) and DP 1.1 HBR-only (bw=10) docks NEVER false-trigger retrains.
is_link_degraded() {
    local exp_lanes="$EXPECTED_LANES"
    if [ "$DP_NUM_LANES" -gt 0 ] && [ "$DP_NUM_LANES" -lt "$exp_lanes" ]; then
        exp_lanes="$DP_NUM_LANES"
    fi
    if [ "$exp_lanes" -ge 2 ] && [ "$DP_LANE_CNT" -gt 0 ] && [ "$DP_LANE_CNT" -lt "$exp_lanes" ]; then
        return 0
    fi
    if [ "$DP_BW_CODE" -gt 0 ] && [ "$EXPECTED_MAX_BW_CODE" -gt 6 ]; then
        if [ "$EXPECTED_MAX_BW_CODE" -ge 30 ]; then
            # HBR3 sink: flag 2+ tier collapse (<=HBR 10)
            if [ "$DP_BW_CODE" -le 10 ]; then
                return 0
            fi
        elif [ "$DP_BW_CODE" -lt "$EXPECTED_MAX_BW_CODE" ]; then
            # DP 1.2 HBR2 (20) or DP 1.1 HBR (10) sink dropped below its actual max
            return 0
        fi
    fi
    if [ "$DP_BPP" -eq 18 ]; then
        return 0
    fi
    if [ -n "$DP_STATE" ] && [ "$DP_STATE" != "0x0" ] && [ "$DP_RES" = "0x0@0Hz" ]; then
        return 0
    fi
    return 1
}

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
        "$HOTKEY_WAIT_BIN" --wait-events "$timeout_ms" --uevent \
            --watch-file "$DP_GUARD_CMD_FILE" \
            --watch-file "$EXT_CFG_FILE" \
            --watch-file "$EXT_STATE_FILE" >/dev/null 2>&1 && return 0
    fi
    if [ "$timeout_ms" -le 500 ]; then
        sleep 0.5
    elif [ "$timeout_ms" -le 2000 ]; then
        sleep 2
    else
        sleep 5
    fi
}

# Process CLI requests from sheng-dock-ctl (`reload`, `retrain [rate]`, `trial-dsc`)
process_guard_cli_cmd() {
    [ -r "$DP_GUARD_CMD_FILE" ] || return 0
    local line="" verb="" arg=""
    read -r line < "$DP_GUARD_CMD_FILE" 2>/dev/null || true
    rm -f "$DP_GUARD_CMD_FILE" 2>/dev/null || true
    [ -z "$line" ] && return 0
    read -r verb arg <<EOF
$line
EOF
    log_i "CLI command received: verb=${verb} arg=${arg:-none}"
    read_dp_status
    case "$verb" in
        reload|trial-dsc)
            if [ "$DP_ST" = "connected" ]; then
                probe_dock_identity
                resolve_dock_quirks
                if [ "$verb" = "trial-dsc" ] && [ "$DPCD_DSC_CAP" -eq 1 ]; then
                    EFF_DSC=1
                    EFF_FEC=1
                    EFF_DSC_TRIAL=1
                    EFF_MAX_PCLK_KHZ=675000
                fi
                apply_resolved_dp_knobs
                if [ "$EFF_DSC" -ne "$CUR_DSC_EN" ] || [ "$EFF_DSC_TRIAL" -eq 1 ]; then
                    if [ "$EFF_DSC_TRIAL" -eq 1 ]; then
                        DSC_TRIAL_ACTIVE=1
                        DSC_TRIAL_START_SEC=$(read_uptime_sec)
                        DSC_TRIAL_KEY="$DOCK_KEY"
                        log_i "DSC_TRIAL: starting live DSC trial on ${DOCK_KEY} (window=${DSC_TRIAL_WINDOW_SEC}s)"
                    fi
                    retrain_dp_with_lclk "$EXPECTED_MAX_RATE_KHZ" 0 "$EFF_DSC" "$EFF_MAX_PCLK_KHZ"
                    sync_mcfr_for_dp_power 1
                    read_dp_debug_snapshot || true
                fi
                publish_dock_profile
            fi
            ;;
        retrain)
            if [ "$DP_ST" = "connected" ]; then
                probe_dock_identity
                resolve_dock_quirks
                local req_lclk="$EXPECTED_MAX_RATE_KHZ"
                if [ -n "$arg" ] && [ "$arg" != "auto" ]; then
                    req_lclk=$(sanitize_lclk_khz "$arg")
                fi
                local req_pclk
                req_pclk=$(compute_max_pclk_khz "$req_lclk" "$EXPECTED_LANES" "$EFF_DSC")
                PLUG_STEPDOWN_LOCKED=0
                retrain_dp_with_lclk "$req_lclk" 0 "$EFF_DSC" "$req_pclk"
                sync_mcfr_for_dp_power 1
                read_dp_debug_snapshot || true
                if verify_recovered_link 64; then
                    rm -f "$DP_FAULT_FILE" 2>/dev/null || true
                fi
                publish_dock_profile
            fi
            ;;
    esac
}

if [ "${SHENG_DP_GUARD_SOURCE_ONLY:-0}" = "1" ]; then
    return 0 2>/dev/null || exit 0
fi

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
trap cleanup_all EXIT INT TERM

log_i "Started sheng-dp-guard (Universal Dock v2) pid=$$"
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
    process_guard_cli_cmd
    read_dp_status

    # Fast-disconnect DSC self-learning rollback: if DSC trial/auto dropped DP while cable STILL plugged!
    if [ "$DSC_TRIAL_ACTIVE" -eq 1 ] && [ "$DP_ST" != "connected" ] && is_typec_plugged; then
        NOW_SEC=$(read_uptime_sec)
        if [ $((NOW_SEC - DSC_TRIAL_START_SEC)) -le "$DSC_TRIAL_WINDOW_SEC" ]; then
            handle_dsc_trial_failure "fast_disconnect_while_plugged"
        fi
    fi

    # Reset per-physical-plug state ONLY when Type-C cable is truly unplugged
    if ! is_typec_plugged; then
        PLUG_RETRAIN_DONE=0
        PLUG_RECOVERY_COUNT=0
        LAST_RECOVERY_EPOCH=0
        PLUG_STEPDOWN_LOCKED=0
        DSC_TRIAL_ACTIVE=0
    fi

    # Guard vendor batterysecret strictly while Type-C DP is active; restore immediately on unplug
    if has_typec_dp || [ "$DP_ST" = "connected" ]; then
        pause_batterysecret_for_dp
    else
        resume_batterysecret_if_paused
        rebind_usb2_hub_if_unbound
    fi

    if [ "$DP_ST" = "connected" ]; then
        if [ "$PREV_ST" != "connected" ]; then
            PREV_ST="connected"
            DP_SF_POWER_MODE=""
            MCFR_PENDING_SETTLE=0
            MCFR_JUST_ENABLED=0
            LAST_STEADY_SEC=$(read_uptime_sec)
            pause_batterysecret_for_dp 1
            reconcile_dp_power_and_mcfr 1
            # Probe DPCD capabilities + USB dock identity & resolve layered quirks early
            enable_idle_usb3_autosuspend 500
            sleep 2
            probe_dock_identity
            resolve_dock_quirks
            enable_idle_usb3_autosuspend 500
            # Complete dock-appropriate cold-plug settle window
            _rem_settle=$((EFF_COLD_SETTLE_S - 2))
            [ "$_rem_settle" -lt 1 ] && _rem_settle=1
            while [ "$_rem_settle" -gt 0 ]; do
                if [ "$_rem_settle" -ge 2 ]; then
                    sleep 2
                    _rem_settle=$((_rem_settle - 2))
                else
                    sleep 1
                    _rem_settle=0
                fi
                enable_idle_usb3_autosuspend 500
            done
            read_dp_status
            if [ "$DP_ST" = "connected" ] && read_dp_debug_snapshot; then
                # Re-probe once USB hubs/billboards have finished enumerating
                probe_dock_identity
                resolve_dock_quirks
                apply_resolved_dp_knobs
                reconcile_dp_power_and_mcfr 1
                read_typec_power_diag
                log_i "Connected [${DOCK_LABEL} key=${DOCK_KEY} oui=${DOCK_OUI} devid='${DOCK_DEVID}' branch=${DPCD_IS_BRANCH} dpcd=1.${DPCD_REV_HEX#1} max=${DPCD_MAX_RATE_KHZ}x${DPCD_MAX_LANES} crc0246=${DPCD_0246_HEX} rules='${Q_MATCHED_RULES}']: state=$DP_STATE rate=$DP_LINK_RATE res=$DP_RES bpp=$DP_BPP bw=$DP_BW_CODE lanes=$DP_LANE_CNT/$DP_NUM_LANES eff_dsc=$EFF_DSC eff_pclk=$EFF_MAX_PCLK_KHZ v=$DP_VLVL p=$DP_PLVL ($TYPEC_DIAG)"

                if is_dp_actively_lit; then
                    # Promote DSC if policy changed (e.g. direct native DP monitor or explicit dsc=trial)
                    if [ "$EFF_DSC" -ne "$CUR_DSC_EN" ] && [ "$PLUG_RETRAIN_DONE" -eq 0 ] && [ "$PLUG_STEPDOWN_LOCKED" -eq 0 ]; then
                        if [ "$EFF_DSC_TRIAL" -eq 1 ]; then
                            DSC_TRIAL_ACTIVE=1
                            DSC_TRIAL_START_SEC=$(read_uptime_sec)
                            DSC_TRIAL_KEY="$DOCK_KEY"
                            log_i "DSC_TRIAL: applying DSC=1 trial on ${DOCK_KEY} (window=${DSC_TRIAL_WINDOW_SEC}s)"
                        else
                            log_i "Policy DSC mismatch (cur=${CUR_DSC_EN} -> eff=${EFF_DSC}) -> running single clean retrain"
                        fi
                        PLUG_RETRAIN_DONE=1
                        retrain_dp_link_once 0
                        sync_mcfr_for_dp_power 1
                        enable_idle_usb3_autosuspend 500
                        read_dp_debug_snapshot || true
                    elif is_link_degraded && [ "$PLUG_RETRAIN_DONE" -eq 0 ] && [ "$PLUG_STEPDOWN_LOCKED" -eq 0 ]; then
                        log_i "Cold-plug link degraded (got bw=$DP_BW_CODE/${EXPECTED_MAX_BW_CODE} lanes=$DP_LANE_CNT/${EXPECTED_LANES} bpp=$DP_BPP) -> running single auto retrain (max 1/plug)"
                        PLUG_RETRAIN_DONE=1
                        retrain_dp_link_once 0
                        sync_mcfr_for_dp_power 1
                        enable_idle_usb3_autosuspend 500
                        read_dp_status
                        if [ "$DP_ST" = "connected" ] && read_dp_debug_snapshot; then
                            log_i "Post-retrain snapshot: state=$DP_STATE rate=$DP_LINK_RATE res=$DP_RES bpp=$DP_BPP bw=$DP_BW_CODE lanes=$DP_LANE_CNT/$DP_NUM_LANES v=$DP_VLVL p=$DP_PLVL"
                        fi
                    fi

                    # Initial picture integrity gate (honors EFF_SINK_CRC / DPCD 0x0246 bit5)
                    if [ "$DP_ST" = "connected" ] && is_dp_actively_lit && can_run_recovery; then
                        if is_sink_black_confirmed 1; then
                            recover_black_dp_link "$LAST_L0_ERR" "$LAST_L1_ERR" "$LAST_CRC_SUMMARY"
                        elif [ -n "$LAST_CRC_SUMMARY" ]; then
                            rm -f "$DP_FAULT_FILE" 2>/dev/null || true
                            log_i "Link health verified on connect: $LAST_CRC_SUMMARY"
                        fi
                    fi
                fi
                publish_dock_profile
            fi
            ERR_BASE=$(count_severe_dp_errors)
            LAST_STEADY_SEC=$(read_uptime_sec)
            LAST_V3_CRC_SEC="$LAST_STEADY_SEC"
        else
            # Fast zero-fork MCFR reconciliation on every wakeup (DRM uevent / config / state inotify)
            MCFR_JUST_ENABLED=0
            reconcile_dp_power_and_mcfr 0

            STEADY_INTERVAL=30
            [ -f "$DP_FAULT_FILE" ] && STEADY_INTERVAL=10
            [ "$DSC_TRIAL_ACTIVE" -eq 1 ] && STEADY_INTERVAL=5
            if [ "$DP_EXT_MODE" != "disabled" ] && [ -n "$DP_SF_POWER_MODE" ] && [ "$DP_SF_POWER_MODE" != "On" ]; then
                STEADY_INTERVAL=5
            fi
            NOW_SEC=$(read_uptime_sec)
            if [ $((NOW_SEC - LAST_STEADY_SEC)) -ge "$STEADY_INTERVAL" ]; then
                LAST_STEADY_SEC="$NOW_SEC"
                pause_batterysecret_for_dp 1
                enable_idle_usb3_autosuspend 500
                if [ "$MCFR_JUST_ENABLED" -eq 0 ]; then
                    reconcile_dp_power_and_mcfr 1
                fi

                if is_dp_actively_lit; then
                    ERR_NOW=$(count_severe_dp_errors)
                    [ "$ERR_NOW" -lt "$ERR_BASE" ] && ERR_BASE="$ERR_NOW"
                    ERR_DELTA=$((ERR_NOW - ERR_BASE))
                    ERR_BASE="$ERR_NOW"

                    if [ "$ERR_DELTA" -ge 2 ] && [ "$DSC_TRIAL_ACTIVE" -eq 1 ]; then
                        handle_dsc_trial_failure "severe_link_training_errors"
                        ERR_BASE=$(count_severe_dp_errors)
                    elif [ "$ERR_DELTA" -ge 2 ] && [ "$PLUG_RETRAIN_DONE" -eq 0 ] && [ "$PLUG_STEPDOWN_LOCKED" -eq 0 ]; then
                        if read_dp_debug_snapshot; then
                            read_typec_power_diag
                            log_i "Severe DP errors detected (delta=$ERR_DELTA in ${STEADY_INTERVAL}s): state=$DP_STATE rate=$DP_LINK_RATE res=$DP_RES bpp=$DP_BPP bw=$DP_BW_CODE lanes=$DP_LANE_CNT/$DP_NUM_LANES v=$DP_VLVL p=$DP_PLVL ($TYPEC_DIAG)"
                            if is_link_degraded || [ "$DP_TEST_REQ" = "DP_LINK_STATUS_UPDATED" ]; then
                                log_i "Running single recovery retrain (max 1/plug)"
                                PLUG_RETRAIN_DONE=1
                                retrain_dp_link_once 0
                                sync_mcfr_for_dp_power 1
                                enable_idle_usb3_autosuspend 500
                                read_dp_debug_snapshot || true
                                ERR_BASE=$(count_severe_dp_errors)
                            fi
                        fi
                    fi

                    if [ -f "$DP_FAULT_FILE" ]; then
                        if verify_recovered_link 64; then
                            rm -f "$DP_FAULT_FILE" 2>/dev/null || true
                            log_i "BLACK_SCREEN_GUARD: external link verified healthy in steady state ($DP_CRC_SUMMARY) -> cleared dp_link_fault"
                        fi
                    elif can_run_recovery && probe_dp_lane_errors_light; then
                        NEED_CRC_CHECK=0
                        if [ "$DP_LANE_LOCK_OK" -eq 0 ]; then
                            NEED_CRC_CHECK=1
                        elif [ "$DP_MAX_LANE_ERR" -ge 64 ]; then
                            NEED_CRC_CHECK=1
                        elif is_link_degraded; then
                            NEED_CRC_CHECK=1
                        elif [ "$ERR_DELTA" -ge 1 ]; then
                            NEED_CRC_CHECK=1
                        elif [ "$DSC_TRIAL_ACTIVE" -eq 1 ]; then
                            NEED_CRC_CHECK=1
                        elif [ "$EFF_SINK_CRC" -eq 1 ] && [ "$DP_VLVL" -ge 3 ] && [ $((NOW_SEC - LAST_V3_CRC_SEC)) -ge 60 ]; then
                            NEED_CRC_CHECK=1
                            LAST_V3_CRC_SEC="$NOW_SEC"
                        fi
                        if [ "$NEED_CRC_CHECK" -eq 1 ]; then
                            if is_sink_black_confirmed 0; then
                                recover_black_dp_link "$LAST_L0_ERR" "$LAST_L1_ERR" "$LAST_CRC_SUMMARY"
                                ERR_BASE=$(count_severe_dp_errors)
                            elif [ "$DSC_TRIAL_ACTIVE" -eq 1 ] && [ $((NOW_SEC - DSC_TRIAL_START_SEC)) -ge "$DSC_TRIAL_WINDOW_SEC" ]; then
                                handle_dsc_trial_success
                            fi
                        fi
                        publish_dock_profile
                    fi
                fi
            fi
        fi

        # Re-check config/state/DP right before sleeping to eliminate lost-wakeup stalls
        # if config/state changed while a steady-state tick or settle window was executing.
        reconcile_dp_power_and_mcfr 0
        if [ -r "$DP_GUARD_CMD_FILE" ] || [ "$DP_ST" != "connected" ]; then
            continue
        fi

        if [ "$MCFR_PENDING_SETTLE" -eq 1 ]; then
            wait_dp_idle_or_event 1500
            MCFR_PENDING_SETTLE=0
            reconcile_dp_power_and_mcfr 1
        elif [ "$DSC_TRIAL_ACTIVE" -eq 1 ]; then
            wait_dp_idle_or_event 5000
        elif [ -f "$DP_FAULT_FILE" ]; then
            wait_dp_idle_or_event 10000
        elif [ "$DP_EXT_MODE" != "disabled" ] && [ -n "$DP_SF_POWER_MODE" ] && [ "$DP_SF_POWER_MODE" != "On" ]; then
            wait_dp_idle_or_event 5000
        else
            wait_dp_idle_or_event 30000
        fi
    else
        if [ "$PREV_ST" = "connected" ]; then
            PREV_ST="disconnected"
            DP_SF_POWER_MODE=""
            sync_mcfr_for_dp_power
            if ! is_typec_plugged; then
                reset_link_bw_auto
                resume_batterysecret_if_paused
                rebind_usb2_hub_if_unbound
                PLUG_RETRAIN_DONE=0
                PLUG_RECOVERY_COUNT=0
                LAST_RECOVERY_EPOCH=0
                PLUG_STEPDOWN_LOCKED=0
                publish_dock_profile
            fi
        elif [ -z "$PREV_ST" ]; then
            PREV_ST="disconnected"
            DP_SF_POWER_MODE=""
            sync_mcfr_for_dp_power
            reset_link_bw_auto
            if ! is_typec_plugged && ! has_typec_dp; then
                resume_batterysecret_if_paused
                rebind_usb2_hub_if_unbound
            fi
            publish_dock_profile
        else
            sync_mcfr_for_dp_power
        fi
        if has_typec_dp; then
            wait_dp_idle_or_event 500
        else
            wait_dp_idle_or_event 60000
        fi
    fi
done
