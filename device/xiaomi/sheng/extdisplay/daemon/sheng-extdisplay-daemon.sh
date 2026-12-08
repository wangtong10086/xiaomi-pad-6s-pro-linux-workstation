#!/system/bin/sh
# Xiaomi Pad 6S Pro (sheng) External Display 4-Mode Controller, Primary Display,
# Brightness Helper Supervisor, Win+P / Media Key Supervisor & Fail-Safe Daemon
# Modes: mirror | extend | external_only | disabled
# Target output: dynamic auto | <W>x<H>@<Hz> (filters synthetic parentModeId!=-1 modes; never fights DP link stabilization)

APP_PKG="com.xiaomi.sheng.extdisplay"
APP_FILES="/data/user/0/${APP_PKG}/files"
CMD_FILE="${APP_FILES}/cmd"
STATE_FILE="${APP_FILES}/state"
CFG_DIR="/data/adb/sheng-extdisplay"
CFG_FILE="${CFG_DIR}/config"
TARGET_MODE_FILE="${CFG_DIR}/target_mode"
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

if [ "${SHENG_EXTDISPLAY_SOURCE_ONLY:-0}" != "1" ]; then
    mkdir -p "$CFG_DIR" 2>/dev/null || true
fi

# Load persistent user preferences (default: extend, auto optimal mode, internal primary, 100% brightness)
MODE="extend"
TARGET_MODE="auto"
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

is_valid_freq() {
    case "$1" in
        ''|*[!0-9]*) return 1 ;;
    esac
    [ "$1" -ge 20 ] && [ "$1" -le 360 ]
}

normalize_target_mode() {
    local raw="$1"
    if [ -z "$raw" ] || [ "$raw" = "auto" ] || [ "$raw" = "AUTO" ]; then
        echo "auto"
        return 0
    fi
    local norm
    norm=$(printf '%s' "$raw" | tr 'X' 'x')
    case "$norm" in
        [0-9]*x[0-9]*@[0-9]*)
            local res_part="${norm%@*}"
            local hz_part="${norm#*@}"
            local w_part="${res_part%x*}"
            local h_part="${res_part#*x}"
            # Support optional decimal Hz (e.g. 59.94 -> 60)
            local hz_int=""
            case "$hz_part" in
                *[!0-9.]*) echo "auto"; return 1 ;;
                *.*)
                    hz_int=$(awk -v f="$hz_part" 'BEGIN { printf "%d", int(f + 0.5) }')
                    ;;
                *)
                    hz_int="$hz_part"
                    ;;
            esac
            case "$w_part" in ''|*[!0-9]*) echo "auto"; return 1 ;; esac
            case "$h_part" in ''|*[!0-9]*) echo "auto"; return 1 ;; esac
            case "$hz_int" in ''|*[!0-9]*) echo "auto"; return 1 ;; esac
            if [ "$w_part" -ge 320 ] && [ "$w_part" -le 7680 ] && \
               [ "$h_part" -ge 240 ] && [ "$h_part" -le 4320 ] && \
               [ "$hz_int" -ge 20 ] && [ "$hz_int" -le 360 ]; then
                echo "${w_part}x${h_part}@${hz_int}"
                return 0
            fi
            ;;
    esac
    echo "auto"
    return 1
}

if [ "${SHENG_EXTDISPLAY_SOURCE_ONLY:-0}" != "1" ]; then
    if [ -f "$CFG_FILE" ]; then
        . "$CFG_FILE" 2>/dev/null || true
    fi
    # Dedicated target_mode file survives helper's updateConfigBrightnessAndPrimary() rewrites
    if [ -r "$TARGET_MODE_FILE" ]; then
        _tm_saved=""
        read -r _tm_saved < "$TARGET_MODE_FILE" 2>/dev/null || true
        [ -n "$_tm_saved" ] && TARGET_MODE="$_tm_saved"
    fi
fi
case "$MODE" in
    mirror|extend|external_only|disabled) ;;
    *) MODE="extend" ;;
esac
TARGET_MODE=$(normalize_target_mode "$TARGET_MODE") || TARGET_MODE="auto"
if [ "$TARGET_MODE" != "auto" ]; then
    FREQ="${TARGET_MODE#*@}"
fi
if ! is_valid_freq "$FREQ"; then
    FREQ="120"
fi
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
TARGET_MODE=$TARGET_MODE
FREQ=$FREQ
PRIMARY=$PRIMARY
EXT_BRIGHTNESS=$EXT_BRIGHTNESS
EOF
    chmod 644 "${CFG_FILE}.tmp" 2>/dev/null || true
    mv "${CFG_FILE}.tmp" "$CFG_FILE" 2>/dev/null || true

    printf '%s\n' "$TARGET_MODE" > "${TARGET_MODE_FILE}.tmp" 2>/dev/null || true
    chmod 644 "${TARGET_MODE_FILE}.tmp" 2>/dev/null || true
    mv "${TARGET_MODE_FILE}.tmp" "$TARGET_MODE_FILE" 2>/dev/null || true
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

# Parse real native hardware modes (parentModeId == -1) from a `dumpsys display` stream on stdin.
# Filters out Android 16 synthetic scaling duplicates (parentModeId >= 0) and deduplicates WxH@roundedHz,
# sorted descending by pixel area (W*H), then width, then rounded Hz.
# Prints:
#   SUPPORTED_MODES=<W>x<H>@<Hz>,...
#   MATCH=<mid> <mw> <mh> <exact_fps> <rfps> <cur_id>   (when want_target != "")
#   DNAME=<display name>
#   DRES=<active WxH>
#   FPS=<rounded active renderFrameRate>
#   ENABLED=<0|1>
#   STATE=<ON|OFF|...>
parse_dumpsys_display_ext() {
    local tid="${1:-}"
    local want_target="${2:-}"
    awk -v tid="$tid" -v want="$want_target" '
        function abs_v(x) { return x < 0 ? -x : x }
        /DisplayDeviceInfo\{"/ && $0 !~ /内置屏幕/ && !got_ddi {
            got_ddi = 1
            if (match($0, /DisplayDeviceInfo\{"[^"]+"/)) {
                dname = substr($0, RSTART+19, RLENGTH-20)
            }
            if (match($0, /, [0-9]+ x [0-9]+,/)) {
                dres = substr($0, RSTART+2, RLENGTH-3)
                gsub(/ /, "", dres)
            }
            if (match($0, /renderFrameRate [0-9.]+/)) {
                rf_raw = substr($0, RSTART+16, RLENGTH-16)
                rf_int = int(rf_raw + 0.5)
            }
            if (match($0, /modeId [0-9]+/)) {
                cur_id = substr($0, RSTART+7, RLENGTH-7)
            }
            if (match($0, /defaultModeId [0-9]+/)) {
                def_id = substr($0, RSTART+14, RLENGTH-14)
            }
            if (match($0, /userPreferredModeId -?[0-9]+/)) {
                up_id = substr($0, RSTART+20, RLENGTH-20)
            }
            s = $0
            while (match(s, /\{id=[0-9]+,[^}]+\}/)) {
                m = substr(s, RSTART, RLENGTH)
                s = substr(s, RSTART + RLENGTH)
                # Filter out Android 16 synthetic aspect-ratio override modes (parentModeId >= 0)
                pm = -1
                if (match(m, /parentModeId=-?[0-9]+/)) {
                    pm = substr(m, RSTART+13, RLENGTH-13) + 0
                }
                if (pm != -1) continue

                mid=""; mw=0; mh=0; mfps=""
                if (match(m, /id=[0-9]+/)) mid = substr(m, RSTART+3, RLENGTH-3)
                if (match(m, /width=[0-9]+/)) mw = substr(m, RSTART+6, RLENGTH-6) + 0
                if (match(m, /height=[0-9]+/)) mh = substr(m, RSTART+7, RLENGTH-7) + 0
                if (match(m, /fps=[0-9.]+/)) mfps = substr(m, RSTART+4, RLENGTH-4)
                if (mid == "" || mw <= 0 || mh <= 0 || mfps == "") continue

                rfps = int((mfps + 0) + 0.5)
                if (rfps < 20) continue
                if (mid == def_id) {
                    def_w = mw; def_h = mh; def_fps = mfps + 0; def_rfps = rfps
                }
                if (mid == cur_id) {
                    cur_w = mw; cur_h = mh; cur_rfps = rfps
                }
                key = mw "x" mh "@" rfps
                if (!(key in seen) || (mfps + 0) > best_fps[key]) {
                    if (!(key in seen)) {
                        n_modes++
                        m_key[n_modes] = key
                        seen[key] = n_modes
                    }
                    best_mid[key] = mid
                    best_w[key] = mw
                    best_h[key] = mh
                    best_fps[key] = mfps + 0
                    best_fps_str[key] = mfps
                    best_rfps[key] = rfps
                }
            }
        }
        tid != "" && /^  Display [0-9]+:/ {
            cur_ld = $2; sub(":", "", cur_ld)
        }
        tid != "" && cur_ld == tid && /mIsEnabled=true/ {
            ld_enabled = 1
        }
        tid != "" && cur_ld == tid && /state [A-Z]+,/ && ld_state == "" {
            if (match($0, /state [A-Z]+/)) {
                ld_state = substr($0, RSTART+6, RLENGTH-6)
            }
        }
        END {
            # Sort deduplicated native modes descending by W*H, then W, then rfps (POSIX awk)
            for (i = 1; i <= n_modes; i++) {
                for (j = i + 1; j <= n_modes; j++) {
                    ki = m_key[i]; kj = m_key[j]
                    ai = best_w[ki] * best_h[ki]
                    aj = best_w[kj] * best_h[kj]
                    swap = 0
                    if (aj > ai) swap = 1
                    else if (aj == ai && best_w[kj] > best_w[ki]) swap = 1
                    else if (aj == ai && best_w[kj] == best_w[ki] && best_rfps[kj] > best_rfps[ki]) swap = 1
                    if (swap) {
                        m_key[i] = kj; m_key[j] = ki
                    }
                }
            }
            modes_csv = ""
            has_uhd_50 = 0
            for (i = 1; i <= n_modes; i++) {
                k = m_key[i]
                modes_csv = (modes_csv == "" ? k : modes_csv "," k)
                if (best_w[k] == 3840 && best_h[k] == 2160 && best_rfps[k] >= 50) {
                    has_uhd_50 = 1
                }
            }
            if (dname != "") print "DNAME=" dname
            if (dres != "") print "DRES=" dres
            if (rf_int > 0) print "FPS=" rf_int
            else if (cur_rfps > 0) print "FPS=" cur_rfps
            if (ld_enabled == 1) print "ENABLED=1"
            if (ld_state != "") print "STATE=" ld_state
            if (modes_csv != "") print "SUPPORTED_MODES=" modes_csv

            if (want != "" && n_modes > 0) {
                # Android 16 mutates BOTH userPreferredModeId and defaultModeId when
                # set-user-preferred-display-mode is called; ignore mutated defaultModeId
                # so target_mode=auto always restores the true optimal native mode!
                if (up_id != "" && up_id != "-1" && def_id == up_id) {
                    def_w = 0; def_h = 0
                }
                pick = ""
                if (want != "auto") {
                    # Exact WxH@Hz match
                    if (want in seen) {
                        pick = want
                    } else {
                        # Tolerance +/- 1 Hz at exact WxH (e.g. 59.94 vs 60)
                        at_pos = index(want, "@")
                        if (at_pos > 1) {
                            w_res = substr(want, 1, at_pos - 1)
                            w_hz = substr(want, at_pos + 1) + 0
                            best_diff = 999
                            for (i = 1; i <= n_modes; i++) {
                                k = m_key[i]
                                if ((best_w[k] "x" best_h[k]) == w_res) {
                                    d = abs_v(best_rfps[k] - w_hz)
                                    if (d <= 1 && d < best_diff) {
                                        best_diff = d
                                        pick = k
                                    }
                                }
                            }
                        }
                    }
                }
                # Auto mode (or clean fallback when saved target_mode is unsupported on current monitor):
                # 1) Highest Hz at defaultMode resolution if that resolution supports >= 50Hz
                if (pick == "" && def_w > 0 && def_h > 0) {
                    for (i = 1; i <= n_modes; i++) {
                        k = m_key[i]
                        if (best_w[k] == def_w && best_h[k] == def_h && best_rfps[k] >= 50) {
                            pick = k
                            break
                        }
                    }
                }
                # 2) Highest native W*H with >= 50Hz (skip cinema 4096x2160 if standard 3840x2160@>=50 exists)
                if (pick == "") {
                    for (i = 1; i <= n_modes; i++) {
                        k = m_key[i]
                        if (best_rfps[k] < 50) continue
                        if (has_uhd_50 && best_w[k] == 4096 && best_h[k] == 2160) continue
                        pick = k
                        break
                    }
                }
                # 3) Fallback to defaultMode or largest available mode (e.g. 4K30-only sink)
                if (pick == "" && def_w > 0 && def_h > 0) {
                    for (i = 1; i <= n_modes; i++) {
                        k = m_key[i]
                        if (best_w[k] == def_w && best_h[k] == def_h) {
                            pick = k
                            break
                        }
                    }
                }
                if (pick == "") pick = m_key[1]
                print "MATCH=" best_mid[pick] " " best_w[pick] " " best_h[pick] " " best_fps_str[pick] " " best_rfps[pick] " " cur_id
            }
        }
    '
}

get_ext_info() {
    # Sets EXT_NAME, EXT_RES, EXT_HZ, EXT_ENABLED, EXT_STATE, EXT_SUPPORTED_MODES
    EXT_NAME="外接显示器"
    EXT_RES=""
    EXT_HZ=""
    EXT_ENABLED="0"
    EXT_STATE="OFF"
    EXT_SUPPORTED_MODES=""

    # Stream dumpsys SurfaceFlinger directly into awk (avoids >128KB execve argv overflow on printf)
    local sf_parsed _sf_k _sf_v
    sf_parsed=$(dumpsys SurfaceFlinger 2>/dev/null | awk '
        /displayName="[^"]+"/ && $0 !~ /内置屏幕/ && pname == "" {
            if (match($0, /displayName="[^"]+"/)) {
                pname = substr($0, RSTART+13, RLENGTH-14)
            }
        }
        /Follower Display|Pacesetter Display/ {
            if ($0 !~ /4630947038039379843/) { in_ext=1; next }
        }
        in_ext && /activeMode=/ {
            if (match($0, /resolution=[0-9]+x[0-9]+/)) {
                res = substr($0, RSTART+11, RLENGTH-11)
            }
            if (match($0, /vsyncRate=[0-9]+/)) {
                hz = substr($0, RSTART+10, RLENGTH-10)
            }
            in_ext = 0
        }
        END {
            if (res != "") print "RES=" res
            if (hz != "") print "HZ=" hz
            if (pname != "") print "PNAME=" pname
        }
    ')
    if [ -n "$sf_parsed" ]; then
        while IFS='=' read -r _sf_k _sf_v; do
            case "$_sf_k" in
                RES) [ -n "$_sf_v" ] && EXT_RES="$_sf_v" ;;
                HZ) [ -n "$_sf_v" ] && EXT_HZ="$_sf_v" ;;
                PNAME) [ -n "$_sf_v" ] && EXT_NAME="$_sf_v" ;;
            esac
        done <<EOF
$sf_parsed
EOF
    fi

    local dinfo _dk _dv
    dinfo=$(dumpsys display 2>/dev/null | parse_dumpsys_display_ext "${1:-}" "")
    if [ -n "$dinfo" ]; then
        while IFS='=' read -r _dk _dv; do
            case "$_dk" in
                ENABLED) [ "$_dv" = "1" ] && EXT_ENABLED="1" ;;
                STATE) [ -n "$_dv" ] && EXT_STATE="$_dv" ;;
                FPS) [ -n "$_dv" ] && [ "$_dv" != "0" ] && EXT_HZ="$_dv" ;;
                DRES) [ -z "$EXT_RES" ] && [ -n "$_dv" ] && EXT_RES="$_dv" ;;
                DNAME)
                    if [ -n "$_dv" ] && [ "$EXT_NAME" = "外接显示器" ]; then
                        EXT_NAME="$_dv"
                    fi
                    ;;
                SUPPORTED_MODES) [ -n "$_dv" ] && EXT_SUPPORTED_MODES="$_dv" ;;
            esac
        done <<EOF
$dinfo
EOF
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
        if is_valid_freq "$EXT_HZ"; then
            FREQ="$EXT_HZ"
        fi
    else
        ext_id=""
        EXT_NAME=""
        EXT_RES=""
        EXT_HZ=""
        EXT_SUPPORTED_MODES=""
        EXT_ENABLED="0"
        EXT_STATE="OFF"
    fi

    cat > "${STATE_FILE}.tmp" <<EOF
connected=${connected}
mode=${MODE}
freq=${FREQ}
target_mode=${TARGET_MODE}
ext_id=${ext_id}
name=${EXT_NAME}
res=${EXT_RES}
hz=${EXT_HZ}
supported_modes=${EXT_SUPPORTED_MODES}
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
            --es target_mode "$TARGET_MODE" \
            --es ext_id "$ext_id" \
            --es name "$EXT_NAME" \
            --es res "$EXT_RES" \
            --es hz "$EXT_HZ" \
            --es supported_modes "$EXT_SUPPORTED_MODES" \
            --ez internal_off "$( [ "$internal_off" = "1" ] && echo true || echo false )" \
            --es primary "$PRIMARY" \
            --ei primary_display_id "$PRIMARY_DISPLAY_ID" \
            --ei ext_brightness "$EXT_BRIGHTNESS" \
            --es ext_brightness_backend "$EXT_BRIGHTNESS_BACKEND" \
            --ez linux_foreground "$( [ "$LINUX_FOREGROUND" = "1" ] && echo true || echo false )" \
            >/dev/null 2>&1 || true
    fi
}

wait_sf_mode_settled() {
    local want_res="$1" want_hz="$2"
    [ -z "$want_res" ] && return 0
    local _i=0 sf_line sf_res sf_hz
    while [ "$_i" -lt 8 ]; do
        sf_line=$(dumpsys SurfaceFlinger 2>/dev/null | awk '
            /Follower Display|Pacesetter Display/ {
                if ($0 !~ /4630947038039379843/) { in_ext=1; next }
            }
            in_ext && /activeMode=/ {
                r=""; h=""
                if (match($0, /resolution=[0-9]+x[0-9]+/)) r = substr($0, RSTART+11, RLENGTH-11)
                if (match($0, /vsyncRate=[0-9.]+/)) h = int((substr($0, RSTART+10, RLENGTH-10) + 0) + 0.5)
                print r " " h
                exit
            }
        ')
        sf_res=""; sf_hz=""
        read -r sf_res sf_hz <<EOF
$sf_line
EOF
        if [ "$sf_res" = "$want_res" ] && [ "$sf_hz" = "$want_hz" ]; then
            return 0
        fi
        sleep 0.2
        _i=$((_i + 1))
    done
    return 0
}

apply_refresh_rate() {
    local ext_id="$1"
    [ -z "$ext_id" ] && return 0
    [ -f "$DP_LOCK_FILE" ] && return 0

    read_dp_status
    [ "$DP_ST" != "connected" ] && return 0

    local prev_freq="$FREQ"
    local parsed match_line mid w h fps rfps cur_id
    parsed=$(dumpsys display 2>/dev/null | parse_dumpsys_display_ext "$ext_id" "$TARGET_MODE")
    match_line=$(printf '%s\n' "$parsed" | sed -n 's/^MATCH=//p' | head -n 1)

    if [ -n "$match_line" ]; then
        read -r mid w h fps rfps cur_id <<EOF
$match_line
EOF
        if is_valid_freq "$rfps"; then
            FREQ="$rfps"
        fi
        if [ -z "$mid" ] || [ "$mid" != "$cur_id" ]; then
            if [ "$TARGET_MODE" = "auto" ]; then
                # Reset Android 16 mutated userPreferredModeId/defaultModeId cleanly before applying optimal mode
                cmd display clear-user-preferred-display-mode "$ext_id" >/dev/null 2>&1 || true
            fi
            log -t "$LOG_TAG" "Setting external display mode ${w}x${h}@${fps} (target_mode=${TARGET_MODE}, id=${mid}, cur=${cur_id}, ext_id=${ext_id})"
            cmd display set-user-preferred-display-mode "$w" "$h" "$fps" "$ext_id" true >/dev/null 2>&1 || true
            wait_sf_mode_settled "${w}x${h}" "$rfps"
        fi
        if [ "$FREQ" != "$prev_freq" ]; then
            save_config
        fi
    fi
}

INTERNAL_OFF="0"
CONNECTED_ACTIVE="0"
PENDING_REAPPLY_AFTER_GUARD="0"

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
        PENDING_REAPPLY_AFTER_GUARD="0"
        sync_helper_state 0 "" 0 false
        write_state_and_notify 0 "" 0 1
        return 0
    fi

    if [ -f "$DP_LOCK_FILE" ]; then
        log -t "$LOG_TAG" "DP stabilizing lock present; syncing state without cmd display modeset"
        CONNECTED_ACTIVE="1"
        PENDING_REAPPLY_AFTER_GUARD="1"
        sync_helper_state 1 "$ext_id" "$INTERNAL_OFF" false
        write_state_and_notify 1 "$ext_id" "$INTERNAL_OFF" 1
        return 0
    fi

    log -t "$LOG_TAG" "Applying mode=${MODE} target_mode=${TARGET_MODE} freq=${FREQ} primary=${PRIMARY} ext_brightness=${EXT_BRIGHTNESS} ext_id=${ext_id}"

    local move_focus="false"
    case "$MODE" in
        mirror)
            PENDING_REAPPLY_AFTER_GUARD="0"
            restore_internal_screen
            settings put secure mirror_built_in_display 1 >/dev/null 2>&1 || true
            cmd display enable-display "$ext_id" >/dev/null 2>&1 || true
            sleep 0.4
            apply_refresh_rate "$ext_id"
            ;;
        extend)
            PENDING_REAPPLY_AFTER_GUARD="0"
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
                PENDING_REAPPLY_AFTER_GUARD="0"
            elif [ "$DP_ST" = "connected" ]; then
                log -t "$LOG_TAG" "FAILSAFE: DP link fault active -> refusing to power off Display 0"
                restore_internal_screen
                PENDING_REAPPLY_AFTER_GUARD="1"
            else
                restore_internal_screen
                CONNECTED_ACTIVE="0"
                PENDING_REAPPLY_AFTER_GUARD="0"
                sync_helper_state 0 "" 0 false
                write_state_and_notify 0 "" 0 1
                return 0
            fi
            ;;
        disabled)
            PENDING_REAPPLY_AFTER_GUARD="0"
            restore_internal_screen
            cmd display disable-display "$ext_id" >/dev/null 2>&1 || true
            ;;
    esac

    sleep 0.3
    read_dp_status
    if [ "$DP_ST" != "connected" ]; then
        restore_internal_screen
        CONNECTED_ACTIVE="0"
        PENDING_REAPPLY_AFTER_GUARD="0"
        sync_helper_state 0 "" 0 false
        write_state_and_notify 0 "" 0 1
        return 0
    fi

    CONNECTED_ACTIVE="1"
    sync_helper_state 1 "$ext_id" "$INTERNAL_OFF" "$move_focus"
    write_state_and_notify 1 "$ext_id" "$INTERNAL_OFF" 1
}

if [ "${SHENG_EXTDISPLAY_SOURCE_ONLY:-0}" = "1" ]; then
    return 0 2>/dev/null || exit 0
fi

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
        if [ "$MODE" = "external_only" ] && [ "$INTERNAL_OFF" = "0" ]; then
            if [ -f "$DP_FAULT_FILE" ] || [ -f "$DP_LOCK_FILE" ]; then
                PENDING_REAPPLY_AFTER_GUARD="1"
                sync_helper_state 1 "$CUR_EXT_ID" "$INTERNAL_OFF" false
                write_state_and_notify 1 "$CUR_EXT_ID" "$INTERNAL_OFF" 1
            else
                apply_mode "$CUR_EXT_ID"
            fi
        else
            sync_helper_state 1 "$CUR_EXT_ID" "$INTERNAL_OFF" false
            write_state_and_notify 1 "$CUR_EXT_ID" "$INTERNAL_OFF" 1
        fi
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

    # 1. Fail-safe check: if internal LCD is OFF and DP disconnected or link-faulted, restore IMMEDIATELY
    if [ "$INTERNAL_OFF" = "1" ] && { [ "$DP_ST" != "connected" ] || [ -f "$DP_FAULT_FILE" ]; }; then
        log -t "$LOG_TAG" "FAILSAFE: DP disconnected or link-faulted while internal LCD off -> restoring Display 0"
        restore_internal_screen
        if [ "$DP_ST" = "connected" ] && [ -f "$DP_FAULT_FILE" ]; then
            [ "$MODE" = "external_only" ] && PENDING_REAPPLY_AFTER_GUARD="1"
            CUR_EXT_ID=$(get_ext_display_id)
            if [ -n "$CUR_EXT_ID" ]; then
                sync_helper_state 1 "$CUR_EXT_ID" 0 false
                write_state_and_notify 1 "$CUR_EXT_ID" 0 1
            fi
        fi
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
            PENDING_REAPPLY_AFTER_GUARD="0"
            sync_helper_state 0 "" 0 false
            write_state_and_notify 0 "" 0 1
        else
            NEW_EXT_ID=$(get_ext_display_id)
            if [ -z "$NEW_EXT_ID" ]; then
                CUR_EXT_ID=""
                restore_internal_screen
                CONNECTED_ACTIVE="0"
                PENDING_REAPPLY_AFTER_GUARD="0"
                sync_helper_state 0 "" 0 false
                write_state_and_notify 0 "" 0 1
            elif [ "$NEW_EXT_ID" != "$CUR_EXT_ID" ]; then
                CUR_EXT_ID="$NEW_EXT_ID"
                sync_helper_state 1 "$CUR_EXT_ID" "$INTERNAL_OFF" false
                write_state_and_notify 1 "$CUR_EXT_ID" "$INTERNAL_OFF" 1
            fi
        fi
    fi

    # 2b. Re-apply deferred mode once dp_stabilizing & dp_link_fault clear (instant inotify wakeup)
    if [ "$PENDING_REAPPLY_AFTER_GUARD" = "1" ] && [ "$DP_ST" = "connected" ] && \
       [ "$CONNECTED_ACTIVE" = "1" ] && [ ! -f "$DP_LOCK_FILE" ] && [ ! -f "$DP_FAULT_FILE" ]; then
        CUR_EXT_ID=$(get_ext_display_id)
        if [ -n "$CUR_EXT_ID" ]; then
            log -t "$LOG_TAG" "DP guard cleared -> re-applying deferred mode=${MODE} ext_id=${CUR_EXT_ID}"
            PENDING_REAPPLY_AFTER_GUARD="0"
            apply_mode "$CUR_EXT_ID"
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
            NEW_TARGET_MODE=""
            NEW_FREQ=""
            NEW_PRIMARY=""
            NEW_BRIGHTNESS=""
            NEW_ACTION=""
            while IFS='=' read -r k v; do
                case "$k" in
                    mode) NEW_MODE="$v" ;;
                    target_mode) NEW_TARGET_MODE="$v" ;;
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
                if [ -n "$NEW_TARGET_MODE" ]; then
                    NORM_TM=$(normalize_target_mode "$NEW_TARGET_MODE") || NORM_TM=""
                    if [ -n "$NORM_TM" ]; then
                        if [ "$NORM_TM" != "$TARGET_MODE" ]; then
                            TARGET_MODE="$NORM_TM"
                            MODE_FREQ_CHANGED=1
                        else
                            # Explicit target_mode command re-applies in case current output drifted
                            MODE_FREQ_CHANGED=1
                        fi
                        if [ "$TARGET_MODE" != "auto" ]; then
                            FREQ="${TARGET_MODE#*@}"
                        fi
                    fi
                elif [ -n "$NEW_FREQ" ] && is_valid_freq "$NEW_FREQ"; then
                    if [ "$NEW_FREQ" != "$FREQ" ]; then
                        FREQ="$NEW_FREQ"
                        MODE_FREQ_CHANGED=1
                    fi
                    # Legacy freq-only command: update target_mode at active resolution if connected
                    if [ "$DP_ST" = "connected" ]; then
                        CUR_EXT_ID=$(get_ext_display_id)
                        get_ext_info "$CUR_EXT_ID"
                        if [ -n "$EXT_RES" ]; then
                            TARGET_MODE="${EXT_RES}@${FREQ}"
                            MODE_FREQ_CHANGED=1
                        fi
                    fi
                fi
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
                    if [ -n "$NEW_MODE" ] || [ -n "$NEW_TARGET_MODE" ] || [ -n "$NEW_FREQ" ]; then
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
