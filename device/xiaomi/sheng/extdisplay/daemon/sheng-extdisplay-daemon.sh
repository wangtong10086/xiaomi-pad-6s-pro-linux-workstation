#!/system/bin/sh
# Xiaomi Pad 6S Pro (sheng) External Display 4-Mode Controller, Primary Display,
# Brightness Helper Supervisor, Win+P / Media Key Supervisor & Fail-Safe Daemon
# Modes: mirror | extend | external_only | disabled
# Target output: 2560x1440@120Hz or 60Hz (respects supported modes; never fights DP link stabilization)

APP_PKG="com.xiaomi.sheng.extdisplay"
APP_FILES="/data/user/0/${APP_PKG}/files"
CMD_FILE="${APP_FILES}/cmd"
STATE_FILE="${APP_FILES}/state"
CFG_DIR="/data/adb/sheng-extdisplay"
CFG_FILE="${CFG_DIR}/config"
RUNTIME_ENV_FILE="${CFG_DIR}/runtime.env"
PID_FILE="${CFG_DIR}/daemon.pid"
HOTKEY_PID_FILE="${CFG_DIR}/hotkey.pid"
HOTKEY_LOG="${CFG_DIR}/hotkey.log"
HELPER_PID_FILE="${CFG_DIR}/helper.pid"
HELPER_LOG="${CFG_DIR}/helper.log"
HELPER_MAIN_CLS="com.xiaomi.sheng.extdisplay.helper.Main"
DP_LOCK_FILE="${CFG_DIR}/dp_stabilizing"
DP_FAULT_FILE="${CFG_DIR}/dp_link_fault"
DP_STATUS_SYSFS="/sys/class/drm/card0-DP-1/status"
LINUX_FG_FILE="/mnt/deb_root/run/sheng-hwc/linux_foreground"
LOG_TAG="sheng-extdisplay"

mkdir -p "$CFG_DIR" 2>/dev/null || true

# Load persistent user preferences (default: extend, 120Hz, internal primary, 100% brightness)
MODE="extend"
FREQ="120"
PRIMARY="internal"
EXT_BRIGHTNESS="100"
PRIMARY_DISPLAY_ID="0"
EXT_BRIGHTNESS_BACKEND="hwc"
LINUX_FOREGROUND="0"

clamp_brightness() {
    local v="$1"
    case "$v" in
        ''|*[!0-9]*) echo "100"; return 0 ;;
    esac
    if [ "$v" -lt 10 ]; then
        echo "10"
    elif [ "$v" -gt 100 ]; then
        echo "100"
    else
        echo "$v"
    fi
}

if [ -f "$CFG_FILE" ]; then
    . "$CFG_FILE" 2>/dev/null || true
fi
case "$MODE" in
    mirror|extend|external_only|disabled) ;;
    *) MODE="extend" ;;
esac
case "$FREQ" in
    120|60) ;;
    *) FREQ="120" ;;
esac
case "$PRIMARY" in
    internal|external) ;;
    *) PRIMARY="internal" ;;
esac
EXT_BRIGHTNESS=$(clamp_brightness "$EXT_BRIGHTNESS")

read_runtime_env() {
    if [ -r "$RUNTIME_ENV_FILE" ]; then
        . "$RUNTIME_ENV_FILE" 2>/dev/null || true
    fi
    case "$PRIMARY" in
        internal|external) ;;
        *) PRIMARY="internal" ;;
    esac
    case "$PRIMARY_DISPLAY_ID" in
        ''|*[!0-9]*) PRIMARY_DISPLAY_ID="0" ;;
    esac
    EXT_BRIGHTNESS=$(clamp_brightness "$EXT_BRIGHTNESS")
    case "$EXT_BRIGHTNESS_BACKEND" in
        ddc|hwc) ;;
        *) EXT_BRIGHTNESS_BACKEND="hwc" ;;
    esac
    if [ -r "$LINUX_FG_FILE" ]; then
        local _lf=""
        while IFS='=' read -r _k _v; do
            if [ "$_k" = "foreground" ]; then
                _lf="$_v"
                break
            fi
        done < "$LINUX_FG_FILE"
        if [ "$_lf" = "1" ]; then
            LINUX_FOREGROUND="1"
        else
            LINUX_FOREGROUND="0"
        fi
    else
        case "$LINUX_FOREGROUND" in
            0|1) ;;
            *) LINUX_FOREGROUND="0" ;;
        esac
    fi
}

save_config() {
    cat > "${CFG_FILE}.tmp" <<EOF
MODE=$MODE
FREQ=$FREQ
PRIMARY=$PRIMARY
EXT_BRIGHTNESS=$EXT_BRIGHTNESS
EOF
    chmod 644 "${CFG_FILE}.tmp" 2>/dev/null || true
    mv "${CFG_FILE}.tmp" "$CFG_FILE" 2>/dev/null || true
}

# Zero-fork sysfs read into DP_ST
DP_ST="disconnected"
read_dp_status() {
    DP_ST="disconnected"
    if [ -r "$DP_STATUS_SYSFS" ]; then
        read -r DP_ST < "$DP_STATUS_SYSFS" 2>/dev/null || DP_ST="disconnected"
    fi
}

find_hotkey_bin() {
    for p in \
        "${CFG_DIR}/sheng-winp-hotkey" \
        "/system_ext/bin/sheng-winp-hotkey" \
        "/system/bin/sheng-winp-hotkey"
    do
        if [ -x "$p" ]; then
            echo "$p"
            return 0
        fi
    done
    return 1
}

find_helper_jar() {
    for p in \
        "${CFG_DIR}/sheng_extdisplay_helper.jar" \
        "/system_ext/framework/sheng_extdisplay_helper.jar" \
        "/system/framework/sheng_extdisplay_helper.jar"
    do
        if [ -r "$p" ]; then
            echo "$p"
            return 0
        fi
    done
    return 1
}

HOTKEY_PID=""
HELPER_PID=""

kill_if_hotkey() {
    local pid="$1"
    [ -z "$pid" ] && return 0
    [ ! -d "/proc/$pid" ] && return 0
    local comm=""
    read -r comm < "/proc/$pid/comm" 2>/dev/null || true
    case "$comm" in
        sheng-winp-hotk*|sheng-winp-hotkey)
            kill "$pid" 2>/dev/null || true
            local _w
            for _w in 1 2 3 4 5; do
                [ ! -d "/proc/$pid" ] && break
                sleep 0.1
            done
            [ -d "/proc/$pid" ] && kill -9 "$pid" 2>/dev/null || true
            ;;
    esac
}

stop_hotkey() {
    if [ -n "$HOTKEY_PID" ]; then
        kill_if_hotkey "$HOTKEY_PID"
        HOTKEY_PID=""
    fi
    if [ -f "$HOTKEY_PID_FILE" ]; then
        local saved_pid=""
        read -r saved_pid < "$HOTKEY_PID_FILE" 2>/dev/null || true
        kill_if_hotkey "$saved_pid"
        rm -f "$HOTKEY_PID_FILE" 2>/dev/null || true
    fi
    local pdir pnum comm
    for pdir in /proc/[0-9]*; do
        [ -r "$pdir/comm" ] || continue
        read -r comm < "$pdir/comm" 2>/dev/null || continue
        case "$comm" in
            sheng-winp-hotk*|sheng-winp-hotkey)
                pnum="${pdir#/proc/}"
                kill_if_hotkey "$pnum"
                ;;
        esac
    done
}

ensure_hotkey_running() {
    # Fast path when supervisor child is alive and not running a replaced "(deleted)" binary
    if [ -n "$HOTKEY_PID" ] && [ -d "/proc/$HOTKEY_PID" ]; then
        local cur_exe
        cur_exe=$(readlink "/proc/$HOTKEY_PID/exe" 2>/dev/null || true)
        case "$cur_exe" in
            *" (deleted)")
                log -t "$LOG_TAG" "Detected replaced sheng-winp-hotkey pid=${HOTKEY_PID} (${cur_exe}), respawning"
                ;;
            *)
                return 0
                ;;
        esac
    fi

    local hbin
    hbin=$(find_hotkey_bin) || return 0

    stop_hotkey

    if [ -f "$HOTKEY_LOG" ]; then
        local sz
        sz=$(stat -c '%s' "$HOTKEY_LOG" 2>/dev/null || echo 0)
        if [ "${sz:-0}" -gt 65536 ]; then
            : > "$HOTKEY_LOG" 2>/dev/null || true
        fi
    fi

    "$hbin" >>"$HOTKEY_LOG" 2>&1 &
    HOTKEY_PID="$!"
    echo "$HOTKEY_PID" > "$HOTKEY_PID_FILE" 2>/dev/null || true
    log -t "$LOG_TAG" "Started sheng-winp-hotkey pid=${HOTKEY_PID} bin=${hbin}"
}

kill_if_helper() {
    local pid="$1"
    [ -z "$pid" ] && return 0
    [ ! -d "/proc/$pid" ] && return 0
    local cmdline=""
    cmdline=$(tr '\0' ' ' < "/proc/$pid/cmdline" 2>/dev/null || true)
    case "$cmdline" in
        *"$HELPER_MAIN_CLS"*)
            kill "$pid" 2>/dev/null || true
            local _w
            for _w in 1 2 3 4 5 6; do
                [ ! -d "/proc/$pid" ] && break
                sleep 0.1
            done
            [ -d "/proc/$pid" ] && kill -9 "$pid" 2>/dev/null || true
            ;;
    esac
}

stop_helper() {
    if [ -n "$HELPER_PID" ]; then
        kill_if_helper "$HELPER_PID"
        HELPER_PID=""
    fi
    if [ -f "$HELPER_PID_FILE" ]; then
        local saved_pid=""
        read -r saved_pid < "$HELPER_PID_FILE" 2>/dev/null || true
        kill_if_helper "$saved_pid"
        rm -f "$HELPER_PID_FILE" 2>/dev/null || true
    fi
    local pdir pnum comm cmdline
    for pdir in /proc/[0-9]*; do
        [ -r "$pdir/comm" ] || continue
        read -r comm < "$pdir/comm" 2>/dev/null || continue
        case "$comm" in
            main|app_process*)
                cmdline=$(tr '\0' ' ' < "$pdir/cmdline" 2>/dev/null || true)
                case "$cmdline" in
                    *"$HELPER_MAIN_CLS"*)
                        pnum="${pdir#/proc/}"
                        kill_if_helper "$pnum"
                        ;;
                esac
                ;;
        esac
    done
}

ensure_helper_running() {
    if [ -n "$HELPER_PID" ] && [ -d "/proc/$HELPER_PID" ]; then
        return 0
    fi

    local hjar
    hjar=$(find_helper_jar) || return 0

    stop_helper

    if [ -f "$HELPER_LOG" ]; then
        local sz
        sz=$(stat -c '%s' "$HELPER_LOG" 2>/dev/null || echo 0)
        if [ "${sz:-0}" -gt 262144 ]; then
            : > "$HELPER_LOG" 2>/dev/null || true
        fi
    fi

    CLASSPATH="$hjar" /system/bin/app_process /system/bin "$HELPER_MAIN_CLS" >>"$HELPER_LOG" 2>&1 &
    HELPER_PID="$!"
    echo "$HELPER_PID" > "$HELPER_PID_FILE" 2>/dev/null || true
    log -t "$LOG_TAG" "Started sheng_extdisplay_helper pid=${HELPER_PID} jar=${hjar}"
    # Brief wait for AF_UNIX ext_ctrl.sock readiness (up to 1.5s)
    local _w
    for _w in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15; do
        [ -S "${CFG_DIR}/ext_ctrl.sock" ] && break
        sleep 0.1
    done
}

helper_rpc() {
    local json="$1"
    local hbin
    hbin=$(find_hotkey_bin) || return 1
    "$hbin" --rpc "$json" >/dev/null 2>&1
}

sync_helper_state() {
    local connected="$1"
    local ext_id="$2"
    local internal_off="$3"
    local move_focus="${4:-false}"

    ensure_helper_running

    local c_bool="false"
    [ "$connected" = "1" ] && c_bool="true"
    local io_bool="false"
    [ "$internal_off" = "1" ] && io_bool="true"
    local eid_num="-1"
    case "$ext_id" in
        ''|*[!0-9]*) eid_num="-1" ;;
        *) eid_num="$ext_id" ;;
    esac

    helper_rpc "{\"id\":1,\"method\":\"sync_state\",\"params\":{\"connected\":${c_bool},\"mode\":\"${MODE}\",\"freq\":\"${FREQ}\",\"primary\":\"${PRIMARY}\",\"extBrightness\":${EXT_BRIGHTNESS},\"extDisplayId\":${eid_num},\"internalOff\":${io_bool},\"moveFocus\":${move_focus}}}" || true
    read_runtime_env
}

cleanup_on_exit() {
    stop_hotkey
    stop_helper
    if [ -f "$PID_FILE" ]; then
        local cur_pid=""
        read -r cur_pid < "$PID_FILE" 2>/dev/null || true
        if [ "$cur_pid" = "$$" ]; then
            rm -f "$PID_FILE" 2>/dev/null || true
        fi
    fi
}

get_ext_display_id() {
    local id=""
    id=$(cmd display get-displays -i --type external 2>/dev/null | grep -oE '[0-9]+' | tail -n 1)
    if [ -z "$id" ]; then
        id=$(cmd display get-displays -c android.hardware.display.category.ALL_INCLUDING_DISABLED -i --type external 2>/dev/null | grep -oE '[0-9]+' | tail -n 1)
    fi
    if [ -z "$id" ]; then
        id=$(dumpsys display 2>/dev/null | awk '
            /^Logical Displays:/ { in_ld=1; next }
            /^DisplayModeDirector:/ { in_ld=0 }
            in_ld && /^  Display [0-9]+:/ {
                cur=$2; sub(":","",cur)
            }
            in_ld && cur != "" && cur != "0" && /type EXTERNAL|EXTERNAL/ {
                print cur
            }
        ' | tail -n 1)
    fi
    echo "$id"
}

get_ext_info() {
    # Sets EXT_NAME, EXT_RES, EXT_HZ, EXT_ENABLED, EXT_STATE
    EXT_NAME="外接显示器"
    EXT_RES="2560x1440"
    EXT_HZ="$FREQ"
    EXT_ENABLED="0"
    EXT_STATE="OFF"

    local sf_dump
    sf_dump=$(dumpsys SurfaceFlinger 2>/dev/null)
    if [ -n "$sf_dump" ]; then
        local sf_line r hz pname
        sf_line=$(printf '%s\n' "$sf_dump" | awk '
            /Follower Display|Pacesetter Display/ {
                if ($0 !~ /4630947038039379843/) { in_ext=1; next }
            }
            in_ext && /activeMode=/ { print; exit }
        ')
        if [ -n "$sf_line" ]; then
            r=$(echo "$sf_line" | sed -n 's/.*resolution=\([0-9]*x[0-9]*\).*/\1/p')
            hz=$(echo "$sf_line" | sed -n 's/.*vsyncRate=\([0-9]*\)\..*/\1/p')
            [ -n "$r" ] && EXT_RES="$r"
            [ -n "$hz" ] && EXT_HZ="$hz"
        fi

        pname=$(printf '%s\n' "$sf_dump" | grep -oE 'displayName="[^"]+"' | grep -v '内置屏幕' | head -n 1 | sed 's/displayName="//;s/"$//')
        [ -n "$pname" ] && EXT_NAME="$pname"
    fi

    if [ -n "$1" ]; then
        local dinfo
        dinfo=$(dumpsys display 2>/dev/null | awk -v tid="$1" '
            /DisplayDeviceInfo\{"/ && $0 !~ /内置屏幕/ {
                if (match($0, /DisplayDeviceInfo\{"[^"]+"/)) {
                    print "DNAME=" substr($0, RSTART+19, RLENGTH-20)
                }
                if (match($0, /renderFrameRate [0-9]+/)) {
                    print "FPS=" substr($0, RSTART+16, RLENGTH-16)
                }
            }
            /^  Display / {
                cur=$2; sub(":","",cur)
            }
            cur == tid && /mIsEnabled=/ { print }
            cur == tid && /state [A-Z]+,/ {
                if (match($0, /state [A-Z]+/)) {
                    print "STATE=" substr($0, RSTART+6, RLENGTH-6)
                }
                exit
            }
        ')
        echo "$dinfo" | grep -q 'mIsEnabled=true' && EXT_ENABLED="1"
        local st fps dname
        st=$(echo "$dinfo" | sed -n 's/^STATE=//p' | head -n 1)
        fps=$(echo "$dinfo" | sed -n 's/^FPS=//p' | head -n 1)
        dname=$(echo "$dinfo" | sed -n 's/^DNAME=//p' | head -n 1)
        [ -n "$st" ] && EXT_STATE="$st"
        [ -n "$fps" ] && [ "$fps" != "0" ] && EXT_HZ="$fps"
        if [ -n "$dname" ] && [ "$EXT_NAME" = "外接显示器" ]; then
            EXT_NAME="$dname"
        fi
    fi
}

write_state_and_notify() {
    local connected="$1"
    local ext_id="$2"
    local internal_off="$3"
    local notify_flag="${4:-1}"

    # Strict invariant: never publish connected=1 without a real external displayId
    if [ "$connected" = "1" ] && [ -z "$ext_id" ]; then
        connected="0"
        internal_off="0"
    fi

    read_runtime_env

    if [ "$connected" != "1" ]; then
        PRIMARY_DISPLAY_ID="0"
    fi

    if [ ! -d "/data/user/0/${APP_PKG}" ]; then
        return 0
    fi

    local app_uid app_ctx
    app_uid=$(stat -c '%u' "/data/user/0/${APP_PKG}" 2>/dev/null)
    [ -z "$app_uid" ] && return 0
    app_ctx=$(ls -Zd "/data/user/0/${APP_PKG}" 2>/dev/null | awk '{print $1}')

    if [ ! -d "$APP_FILES" ]; then
        mkdir -p "$APP_FILES" 2>/dev/null || true
    fi
    chown "${app_uid}:${app_uid}" "$APP_FILES" 2>/dev/null || true
    chmod 700 "$APP_FILES" 2>/dev/null || true
    [ -n "$app_ctx" ] && chcon "$app_ctx" "$APP_FILES" 2>/dev/null || true

    if [ "$connected" = "1" ]; then
        get_ext_info "$ext_id"
    else
        ext_id=""
        EXT_NAME=""
        EXT_RES=""
        EXT_HZ="$FREQ"
        EXT_ENABLED="0"
        EXT_STATE="OFF"
    fi

    cat > "${STATE_FILE}.tmp" <<EOF
connected=${connected}
mode=${MODE}
freq=${FREQ}
ext_id=${ext_id}
name=${EXT_NAME}
res=${EXT_RES}
hz=${EXT_HZ}
enabled=${EXT_ENABLED}
state=${EXT_STATE}
internal_off=${internal_off}
primary=${PRIMARY}
primary_display_id=${PRIMARY_DISPLAY_ID}
ext_brightness=${EXT_BRIGHTNESS}
ext_brightness_backend=${EXT_BRIGHTNESS_BACKEND}
linux_foreground=${LINUX_FOREGROUND}
ts=$(date +%s)
EOF
    chown "${app_uid}:${app_uid}" "${STATE_FILE}.tmp" 2>/dev/null || true
    chmod 600 "${STATE_FILE}.tmp" 2>/dev/null || true
    [ -n "$app_ctx" ] && chcon "$app_ctx" "${STATE_FILE}.tmp" 2>/dev/null || true
    mv "${STATE_FILE}.tmp" "$STATE_FILE" 2>/dev/null || true

    if [ "$notify_flag" = "1" ] && [ "$(getprop sys.boot_completed 2>/dev/null)" = "1" ]; then
        am broadcast --user 0 -f 0x01000020 \
            -n "${APP_PKG}/.StateReceiver" \
            -a "${APP_PKG}.ACTION_STATE_CHANGED" \
            --ez connected "$( [ "$connected" = "1" ] && echo true || echo false )" \
            --es mode "$MODE" \
            --es freq "$FREQ" \
            --es ext_id "$ext_id" \
            --es name "$EXT_NAME" \
            --es res "$EXT_RES" \
            --es hz "$EXT_HZ" \
            --ez internal_off "$( [ "$internal_off" = "1" ] && echo true || echo false )" \
            --es primary "$PRIMARY" \
            --ei primary_display_id "$PRIMARY_DISPLAY_ID" \
            --ei ext_brightness "$EXT_BRIGHTNESS" \
            --es ext_brightness_backend "$EXT_BRIGHTNESS_BACKEND" \
            --ez linux_foreground "$( [ "$LINUX_FOREGROUND" = "1" ] && echo true || echo false )" \
            >/dev/null 2>&1 || true
    fi
}

apply_refresh_rate() {
    local ext_id="$1"
    [ -z "$ext_id" ] && return 0
    [ -f "$DP_LOCK_FILE" ] && return 0

    read_dp_status
    [ "$DP_ST" != "connected" ] && return 0

    local target_mode mid w h fps cur_id
    target_mode=$(dumpsys display 2>/dev/null | awk -v want_hz="$FREQ" '
        /DisplayDeviceInfo\{"/ && $0 !~ /内置屏幕/ {
            if (match($0, /modeId [0-9]+/)) {
                cur_id = substr($0, RSTART+7, RLENGTH-7)
            }
            s = $0
            while (match(s, /\{id=[0-9]+,[^}]+width=[0-9]+, height=[0-9]+, fps=[0-9.]+/)) {
                m = substr(s, RSTART, RLENGTH)
                s = substr(s, RSTART + RLENGTH)
                mid=""; mw=""; mh=""; mfps=""
                if (match(m, /id=[0-9]+/)) mid = substr(m, RSTART+3, RLENGTH-3)
                if (match(m, /width=[0-9]+/)) mw = substr(m, RSTART+6, RLENGTH-6)
                if (match(m, /height=[0-9]+/)) mh = substr(m, RSTART+7, RLENGTH-7)
                if (match(m, /fps=[0-9.]+/)) mfps = substr(m, RSTART+4, RLENGTH-4)
                rfps = int(mfps + 0.5)
                if (mw == 2560 && mh == 1440 && rfps == want_hz) {
                    print mid " " mw " " mh " " mfps " " cur_id
                    exit
                }
            }
            exit
        }
    ')

    if [ -n "$target_mode" ]; then
        read -r mid w h fps cur_id <<EOF
$target_mode
EOF
        if [ -n "$mid" ] && [ "$mid" = "$cur_id" ]; then
            return 0
        fi
        cmd display set-user-preferred-display-mode "$w" "$h" "$fps" "$ext_id" true >/dev/null 2>&1 || true
    fi
}

INTERNAL_OFF="0"
CONNECTED_ACTIVE="0"

restore_internal_screen() {
    cmd display power-reset 0 >/dev/null 2>&1 || true
    INTERNAL_OFF="0"
}

detect_initial_internal_off() {
    if [ -r "$STATE_FILE" ] && grep -q '^internal_off=1$' "$STATE_FILE" 2>/dev/null; then
        INTERNAL_OFF="1"
    fi
}

apply_mode() {
    local ext_id="$1"
    read_dp_status

    if [ "$DP_ST" != "connected" ] || [ -z "$ext_id" ]; then
        if [ "$INTERNAL_OFF" = "1" ]; then
            restore_internal_screen
        fi
        CONNECTED_ACTIVE="0"
        sync_helper_state 0 "" 0 false
        write_state_and_notify 0 "" 0 1
        return 0
    fi

    if [ -f "$DP_LOCK_FILE" ]; then
        log -t "$LOG_TAG" "DP stabilizing lock present; syncing state without cmd display modeset"
        CONNECTED_ACTIVE="1"
        sync_helper_state 1 "$ext_id" "$INTERNAL_OFF" false
        write_state_and_notify 1 "$ext_id" "$INTERNAL_OFF" 1
        return 0
    fi

    log -t "$LOG_TAG" "Applying mode=${MODE} freq=${FREQ} primary=${PRIMARY} ext_brightness=${EXT_BRIGHTNESS} ext_id=${ext_id}"

    local move_focus="false"
    case "$MODE" in
        mirror)
            restore_internal_screen
            settings put secure mirror_built_in_display 1 >/dev/null 2>&1 || true
            cmd display enable-display "$ext_id" >/dev/null 2>&1 || true
            sleep 0.4
            apply_refresh_rate "$ext_id"
            ;;
        extend)
            restore_internal_screen
            settings put secure mirror_built_in_display 0 >/dev/null 2>&1 || true
            cmd display enable-display "$ext_id" >/dev/null 2>&1 || true
            sleep 0.4
            apply_refresh_rate "$ext_id"
            [ "$PRIMARY" = "external" ] && move_focus="true"
            ;;
        external_only)
            settings put secure mirror_built_in_display 0 >/dev/null 2>&1 || true
            cmd display enable-display "$ext_id" >/dev/null 2>&1 || true
            sleep 0.5
            apply_refresh_rate "$ext_id"
            read_dp_status
            if [ "$DP_ST" = "connected" ] && [ ! -f "$DP_FAULT_FILE" ]; then
                cmd display power-off 0 >/dev/null 2>&1 || true
                INTERNAL_OFF="1"
            elif [ "$DP_ST" = "connected" ]; then
                log -t "$LOG_TAG" "FAILSAFE: DP link fault active -> refusing to power off Display 0"
                restore_internal_screen
            else
                restore_internal_screen
                CONNECTED_ACTIVE="0"
                sync_helper_state 0 "" 0 false
                write_state_and_notify 0 "" 0 1
                return 0
            fi
            ;;
        disabled)
            restore_internal_screen
            cmd display disable-display "$ext_id" >/dev/null 2>&1 || true
            ;;
    esac

    sleep 0.3
    read_dp_status
    if [ "$DP_ST" != "connected" ]; then
        restore_internal_screen
        CONNECTED_ACTIVE="0"
        sync_helper_state 0 "" 0 false
        write_state_and_notify 0 "" 0 1
        return 0
    fi

    CONNECTED_ACTIVE="1"
    sync_helper_state 1 "$ext_id" "$INTERNAL_OFF" "$move_focus"
    write_state_and_notify 1 "$ext_id" "$INTERNAL_OFF" 1
}

# Ensure only one daemon instance runs
if [ -f "$PID_FILE" ]; then
    OLD_PID=""
    read -r OLD_PID < "$PID_FILE" 2>/dev/null || true
    if [ -n "$OLD_PID" ] && [ "$OLD_PID" != "$$" ] && [ -d "/proc/$OLD_PID" ]; then
        kill "$OLD_PID" 2>/dev/null || true
        for _w in 1 2 3 4 5 6 7 8 9 10; do
            [ ! -d "/proc/$OLD_PID" ] && break
            sleep 0.2
        done
        [ -d "/proc/$OLD_PID" ] && kill -9 "$OLD_PID" 2>/dev/null || true
    fi
fi
echo "$$" > "$PID_FILE"
trap cleanup_on_exit EXIT TERM INT

# Wait for Android boot completion
while [ "$(getprop sys.boot_completed 2>/dev/null)" != "1" ]; do
    sleep 2
done
sleep 2

# Ensure app notification, overlay (MD3 OSD), & QS tile readiness
if pm path "$APP_PKG" >/dev/null 2>&1; then
    pm grant "$APP_PKG" android.permission.POST_NOTIFICATIONS >/dev/null 2>&1 || true
    appops set --uid "$APP_PKG" SYSTEM_ALERT_WINDOW allow >/dev/null 2>&1 || true
    appops set "$APP_PKG" SYSTEM_ALERT_WINDOW allow >/dev/null 2>&1 || true
    case ",$(settings get secure sysui_qs_tiles 2>/dev/null)," in
        *"ExtDisplayTileService"*) ;;
        *) cmd statusbar add-tile "${APP_PKG}/.ExtDisplayTileService" >/dev/null 2>&1 || true ;;
    esac
fi

# Start privileged helper (DisplayTopology + Dim Engine + Key Routing) & passive hotkey monitor
ensure_helper_running
ensure_hotkey_running

# Strict startup reconciliation: never leave a stale notification when disconnected
CUR_EXT_ID=""
LAST_CMD_SEQ=""
if [ -r "$CMD_FILE" ]; then
    read -r LAST_CMD_SEQ < "$CMD_FILE" 2>/dev/null || true
fi

read_dp_status
if [ "$DP_ST" = "connected" ]; then
    detect_initial_internal_off
    CUR_EXT_ID=$(get_ext_display_id)
    if [ -n "$CUR_EXT_ID" ]; then
        CONNECTED_ACTIVE="1"
        sync_helper_state 1 "$CUR_EXT_ID" "$INTERNAL_OFF" false
        write_state_and_notify 1 "$CUR_EXT_ID" "$INTERNAL_OFF" 1
    else
        restore_internal_screen
        CONNECTED_ACTIVE="0"
        sync_helper_state 0 "" 0 false
        write_state_and_notify 0 "" 0 1
    fi
else
    restore_internal_screen
    CONNECTED_ACTIVE="0"
    sync_helper_state 0 "" 0 false
    write_state_and_notify 0 "" 0 1
fi

LOOP_TICK=0
FAST_TICKS=15

while true; do
    read_dp_status

    # 1. Fail-safe check (400ms): if internal LCD is OFF and DP disconnected or link-faulted, restore IMMEDIATELY
    if [ "$INTERNAL_OFF" = "1" ] && { [ "$DP_ST" != "connected" ] || [ -f "$DP_FAULT_FILE" ]; }; then
        log -t "$LOG_TAG" "FAILSAFE: DP disconnected or link-faulted while internal LCD off -> restoring Display 0"
        restore_internal_screen
    fi

    # 2. Detect DP hotplug transitions with connect debounce & strict disconnect cleanup
    if [ "$DP_ST" = "connected" ] && [ "$CONNECTED_ACTIVE" = "0" ]; then
        FAST_TICKS=25
        for _lk in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20 21 22 23 24; do
            [ ! -f "$DP_LOCK_FILE" ] && break
            sleep 0.5
        done

        STABLE=1
        for _db in 1 2 3 4; do
            sleep 0.3
            read_dp_status
            if [ "$DP_ST" != "connected" ]; then
                STABLE=0
                break
            fi
        done

        if [ "$STABLE" = "1" ]; then
            CUR_EXT_ID=""
            for _try in 1 2 3 4 5 6 7 8; do
                read_dp_status
                if [ "$DP_ST" != "connected" ]; then
                    CUR_EXT_ID=""
                    break
                fi
                CUR_EXT_ID=$(get_ext_display_id)
                [ -n "$CUR_EXT_ID" ] && break
                sleep 0.5
            done

            if [ "$DP_ST" = "connected" ] && [ -n "$CUR_EXT_ID" ]; then
                if [ "$MODE" = "external_only" ] && [ ! -d "/data/user/0/${APP_PKG}" ]; then
                    restore_internal_screen
                    settings put secure mirror_built_in_display 0 >/dev/null 2>&1 || true
                    cmd display enable-display "$CUR_EXT_ID" >/dev/null 2>&1 || true
                    apply_refresh_rate "$CUR_EXT_ID"
                    CONNECTED_ACTIVE="1"
                    sync_helper_state 1 "$CUR_EXT_ID" 0 false
                    write_state_and_notify 1 "$CUR_EXT_ID" 0 1
                else
                    apply_mode "$CUR_EXT_ID"
                fi
            else
                CUR_EXT_ID=""
                restore_internal_screen
                CONNECTED_ACTIVE="0"
                sync_helper_state 0 "" 0 false
                write_state_and_notify 0 "" 0 1
            fi
        fi
    elif [ "$DP_ST" != "connected" ] && [ "$CONNECTED_ACTIVE" = "1" ]; then
        if [ -f "$DP_LOCK_FILE" ]; then
            for _lk in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20 21 22 23 24; do
                [ ! -f "$DP_LOCK_FILE" ] && break
                sleep 0.5
            done
        else
            sleep 0.4
        fi
        read_dp_status
        if [ "$DP_ST" != "connected" ]; then
            log -t "$LOG_TAG" "DP disconnected -> canceling notification, resetting primary, tearing down dim layer"
            CUR_EXT_ID=""
            restore_internal_screen
            CONNECTED_ACTIVE="0"
            sync_helper_state 0 "" 0 false
            write_state_and_notify 0 "" 0 1
        else
            NEW_EXT_ID=$(get_ext_display_id)
            if [ -z "$NEW_EXT_ID" ]; then
                CUR_EXT_ID=""
                restore_internal_screen
                CONNECTED_ACTIVE="0"
                sync_helper_state 0 "" 0 false
                write_state_and_notify 0 "" 0 1
            elif [ "$NEW_EXT_ID" != "$CUR_EXT_ID" ]; then
                CUR_EXT_ID="$NEW_EXT_ID"
                sync_helper_state 1 "$CUR_EXT_ID" "$INTERNAL_OFF" false
                write_state_and_notify 1 "$CUR_EXT_ID" "$INTERNAL_OFF" 1
            fi
        fi
    fi

    # 3. Check for new commands written by the APK (zero-fork builtin read on line 1 seq=)
    if [ -r "$CMD_FILE" ]; then
        CUR_SEQ=""
        read -r CUR_SEQ < "$CMD_FILE" 2>/dev/null || true
        if [ -n "$CUR_SEQ" ] && [ "$CUR_SEQ" != "$LAST_CMD_SEQ" ]; then
            LAST_CMD_SEQ="$CUR_SEQ"
            FAST_TICKS=25
            NEW_MODE=""
            NEW_FREQ=""
            NEW_PRIMARY=""
            NEW_BRIGHTNESS=""
            NEW_ACTION=""
            while IFS='=' read -r k v; do
                case "$k" in
                    mode) NEW_MODE="$v" ;;
                    freq) NEW_FREQ="$v" ;;
                    primary) NEW_PRIMARY="$v" ;;
                    ext_brightness) NEW_BRIGHTNESS="$v" ;;
                    action) NEW_ACTION="$v" ;;
                esac
            done < "$CMD_FILE"

            # Pull latest helper brightness before potentially saving config
            read_runtime_env
            read_dp_status

            if [ "$NEW_ACTION" = "restore_internal" ]; then
                restore_internal_screen
                if [ "$MODE" = "external_only" ]; then
                    MODE="extend"
                    save_config
                fi
                if [ "$DP_ST" = "connected" ]; then
                    CUR_EXT_ID=$(get_ext_display_id)
                    apply_mode "$CUR_EXT_ID"
                else
                    CUR_EXT_ID=""
                    CONNECTED_ACTIVE="0"
                    sync_helper_state 0 "" 0 false
                    write_state_and_notify 0 "" 0 1
                fi
            elif [ "$NEW_ACTION" = "refresh_state" ]; then
                if [ "$DP_ST" = "connected" ]; then
                    CUR_EXT_ID=$(get_ext_display_id)
                    if [ -n "$CUR_EXT_ID" ]; then
                        CONNECTED_ACTIVE="1"
                        sync_helper_state 1 "$CUR_EXT_ID" "$INTERNAL_OFF" false
                        write_state_and_notify 1 "$CUR_EXT_ID" "$INTERNAL_OFF" 0
                    else
                        CONNECTED_ACTIVE="0"
                        sync_helper_state 0 "" 0 false
                        write_state_and_notify 0 "" 0 1
                    fi
                else
                    CUR_EXT_ID=""
                    restore_internal_screen
                    CONNECTED_ACTIVE="0"
                    sync_helper_state 0 "" 0 false
                    write_state_and_notify 0 "" 0 1
                fi
            else
                MODE_FREQ_CHANGED=0
                PRIMARY_CHANGED=0
                BRIGHT_CHANGED=0
                case "$NEW_MODE" in
                    mirror|extend|external_only|disabled)
                        if [ "$NEW_MODE" != "$MODE" ]; then
                            MODE="$NEW_MODE"
                            MODE_FREQ_CHANGED=1
                        fi
                        ;;
                esac
                case "$NEW_FREQ" in
                    120|60)
                        if [ "$NEW_FREQ" != "$FREQ" ]; then
                            FREQ="$NEW_FREQ"
                            MODE_FREQ_CHANGED=1
                        fi
                        ;;
                esac
                case "$NEW_PRIMARY" in
                    internal|external)
                        PRIMARY="$NEW_PRIMARY"
                        PRIMARY_CHANGED=1
                        ;;
                esac
                if [ -n "$NEW_BRIGHTNESS" ]; then
                    EXT_BRIGHTNESS=$(clamp_brightness "$NEW_BRIGHTNESS")
                    BRIGHT_CHANGED=1
                fi

                if [ "$MODE_FREQ_CHANGED" = "0" ] && [ "$PRIMARY_CHANGED" = "0" ] && [ "$BRIGHT_CHANGED" = "0" ]; then
                    if [ -n "$NEW_MODE" ] || [ -n "$NEW_FREQ" ]; then
                        MODE_FREQ_CHANGED=1
                    fi
                fi

                if [ "$MODE_FREQ_CHANGED" = "1" ] || [ "$PRIMARY_CHANGED" = "1" ] || [ "$BRIGHT_CHANGED" = "1" ]; then
                    save_config
                fi

                if [ "$MODE_FREQ_CHANGED" = "1" ]; then
                    if [ "$DP_ST" = "connected" ]; then
                        CUR_EXT_ID=$(get_ext_display_id)
                        apply_mode "$CUR_EXT_ID"
                    else
                        CUR_EXT_ID=""
                        restore_internal_screen
                        CONNECTED_ACTIVE="0"
                        sync_helper_state 0 "" 0 false
                        write_state_and_notify 0 "" 0 1
                    fi
                elif [ "$PRIMARY_CHANGED" = "1" ] || [ "$BRIGHT_CHANGED" = "1" ]; then
                    # Zero-modeset fast path for Primary Display switch or brightness change
                    if [ "$DP_ST" = "connected" ]; then
                        CUR_EXT_ID=$(get_ext_display_id)
                        if [ -n "$CUR_EXT_ID" ]; then
                            CONNECTED_ACTIVE="1"
                            if [ "$BRIGHT_CHANGED" = "1" ]; then
                                helper_rpc "{\"id\":2,\"method\":\"set_ext_brightness\",\"params\":{\"value\":${EXT_BRIGHTNESS},\"showOsd\":false,\"source\":\"cmd\"}}" || true
                            fi
                            if [ "$PRIMARY_CHANGED" = "1" ]; then
                                helper_rpc "{\"id\":3,\"method\":\"set_primary_display\",\"params\":{\"primary\":\"${PRIMARY}\",\"mode\":\"${MODE}\",\"extDisplayId\":${CUR_EXT_ID},\"moveFocus\":true}}" || true
                            fi
                            read_runtime_env
                            write_state_and_notify 1 "$CUR_EXT_ID" "$INTERNAL_OFF" 1
                        else
                            CONNECTED_ACTIVE="0"
                            sync_helper_state 0 "" 0 false
                            write_state_and_notify 0 "" 0 1
                        fi
                    else
                        CUR_EXT_ID=""
                        restore_internal_screen
                        CONNECTED_ACTIVE="0"
                        sync_helper_state 0 "" 0 false
                        write_state_and_notify 0 "" 0 1
                    fi
                fi
            fi
        fi
    fi

    # 4. Supervise sheng_extdisplay_helper & sheng-winp-hotkey periodically (zero-fork check when alive)
    LOOP_TICK=$((LOOP_TICK + 1))
    if [ "$FAST_TICKS" -le 0 ] || [ $((LOOP_TICK % 6)) -eq 0 ]; then
        ensure_helper_running
        ensure_hotkey_running
    fi

    # 5. Event-driven wait (netlink DRM/Type-C/USB uevents + inotify on cmd/dp_link_fault/dp_stabilizing)
    #    with bounded safety heartbeat: <1ms reaction latency & ~0 forks/CPU at idle.
    WAIT_MS=60000
    if [ "$INTERNAL_OFF" = "1" ]; then
        WAIT_MS=5000
    elif [ "$FAST_TICKS" -gt 0 ]; then
        FAST_TICKS=$((FAST_TICKS - 1))
        WAIT_MS=500
    elif [ "$DP_ST" = "connected" ]; then
        WAIT_MS=15000
    fi

    EVENT_WAIT_BIN=""
    if [ -x "${CFG_DIR}/sheng-winp-hotkey" ]; then
        EVENT_WAIT_BIN="${CFG_DIR}/sheng-winp-hotkey"
    elif [ -x "/system_ext/bin/sheng-winp-hotkey" ]; then
        EVENT_WAIT_BIN="/system_ext/bin/sheng-winp-hotkey"
    elif [ -x "/system/bin/sheng-winp-hotkey" ]; then
        EVENT_WAIT_BIN="/system/bin/sheng-winp-hotkey"
    fi

    if [ -n "$EVENT_WAIT_BIN" ]; then
        "$EVENT_WAIT_BIN" --wait-events "$WAIT_MS" --uevent \
            --watch-file "$CMD_FILE" \
            --watch-file "$DP_FAULT_FILE" \
            --watch-file "$DP_LOCK_FILE" >/dev/null 2>&1 || sleep 1
    else
        if [ "$WAIT_MS" -le 500 ]; then
            sleep 0.4
        elif [ "$WAIT_MS" -le 2000 ]; then
            sleep 1.5
        else
            sleep 2.5
        fi
    fi
done
