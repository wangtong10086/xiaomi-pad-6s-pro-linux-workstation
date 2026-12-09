#!/bin/sh
# Host-runnable multi-dock mock & unit test suite for Xiaomi Pad 6S Pro 12.4 (sheng)
# Universal USB-C Dock Compatibility stack:
#   - sheng-dp-guard.sh
#   - dock_quirks.conf
#   - sheng-dock-ctl
#   - sheng-extdisplay-daemon.sh
#
# Covers 9 real-world dock/monitor archetypes & kernel safety invariants without
# needing root or physical hardware.

set -u

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
SHENG_DIR=$(CDPATH= cd -- "$SCRIPT_DIR/../.." && pwd)
GUARD_SH="$SCRIPT_DIR/sheng-dp-guard.sh"
DAEMON_SH="$SHENG_DIR/extdisplay/daemon/sheng-extdisplay-daemon.sh"
QUIRKS_CONF="$SCRIPT_DIR/dock_quirks.conf"
DOCK_CTL="$SCRIPT_DIR/sheng-dock-ctl"
DP_FIX_SH="$SCRIPT_DIR/11-sheng-dp-fix.sh"

TMP_ROOT=$(mktemp -d "${TMPDIR:-/tmp}/sheng_dock_test.XXXXXX")
trap 'rm -rf "$TMP_ROOT"' EXIT INT TERM

PASS_CNT=0
FAIL_CNT=0

assert_eq() {
    local desc="$1" got="$2" want="$3"
    if [ "$got" = "$want" ]; then
        PASS_CNT=$((PASS_CNT + 1))
        printf '  [PASS] %s (%s)\n' "$desc" "$got"
    else
        FAIL_CNT=$((FAIL_CNT + 1))
        printf '  [FAIL] %s: got=%s want=%s\n' "$desc" "$got" "$want" >&2
    fi
}

assert_rc() {
    local desc="$1" got="$2" want="$3"
    assert_eq "$desc" "$got" "$want"
}

assert_contains() {
    local desc="$1" hay="$2" needle="$3"
    case "$hay" in
        *"$needle"*)
            PASS_CNT=$((PASS_CNT + 1))
            printf '  [PASS] %s (contains %s)\n' "$desc" "$needle"
            ;;
        *)
            FAIL_CNT=$((FAIL_CNT + 1))
            printf '  [FAIL] %s: missing "%s" in "%s"\n' "$desc" "$needle" "$hay" >&2
            ;;
    esac
}

# Create fresh isolated mock environment for each archetype
reset_mock_env() {
    rm -rf "$TMP_ROOT/env"
    mkdir -p \
        "$TMP_ROOT/env/state" \
        "$TMP_ROOT/env/app_files" \
        "$TMP_ROOT/env/sys/drm" \
        "$TMP_ROOT/env/sys/typec/port0-partner" \
        "$TMP_ROOT/env/sys/usb/devices/usb1/power" \
        "$TMP_ROOT/env/sys/usb/devices/usb2/power" \
        "$TMP_ROOT/env/sys/usb/devices/2-0:1.0" \
        "$TMP_ROOT/env/sys/usb/drivers/hub" \
        "$TMP_ROOT/env/debugfs/drm_dp/dpcd_regs" \
        "$TMP_ROOT/env/bin"

    echo "connected" > "$TMP_ROOT/env/sys/drm/status"
    echo "enabled" > "$TMP_ROOT/env/sys/drm/enabled"
    echo "On" > "$TMP_ROOT/env/sys/drm/dpms"
    echo "MODE=extend" > "$TMP_ROOT/env/state/config"
    echo "1" > "$TMP_ROOT/env/sys/has_dp"
    echo "1" > "$TMP_ROOT/env/mock_mcfr"
    echo "suspended" > "$TMP_ROOT/env/sys/usb/devices/usb2/power/runtime_status"
    touch "$TMP_ROOT/env/sys/usb/drivers/hub/2-0:1.0"
    : > "$TMP_ROOT/env/sys/usb/drivers/hub/unbind"
    : > "$TMP_ROOT/env/sys/usb/drivers/hub/bind"

    # Mock drm_dp knobs
    for k in dsc_feature_enable fec_feature_enable widebus_mode ssc_enable \
             max_pclk_khz max_lclk_khz max_bw_code link_bw_code lane_count \
             connect_notification_delay_ms disconnect_delay_ms force_multi_func \
             hdcp hpd dpcd; do
        : > "$TMP_ROOT/env/debugfs/drm_dp/$k"
    done
    echo 0 > "$TMP_ROOT/env/debugfs/drm_dp/dsc_feature_enable"
    echo 0 > "$TMP_ROOT/env/debugfs/drm_dp/fec_feature_enable"
    echo 1 > "$TMP_ROOT/env/debugfs/drm_dp/widebus_mode"
    echo 0 > "$TMP_ROOT/env/debugfs/drm_dp/ssc_enable"
    echo 675000 > "$TMP_ROOT/env/debugfs/drm_dp/max_pclk_khz"
    echo 810000 > "$TMP_ROOT/env/debugfs/drm_dp/max_lclk_khz"
    echo 30 > "$TMP_ROOT/env/debugfs/drm_dp/max_bw_code"
    echo 0 > "$TMP_ROOT/env/debugfs/drm_dp/link_bw_code"
    echo 0 > "$TMP_ROOT/env/debugfs/drm_dp/lane_count"

    # Mock `cmd` and `getprop` so recovery/display calls are logged without touching host
    cat > "$TMP_ROOT/env/bin/cmd" <<'EOF'
#!/bin/sh
printf '%s\n' "$*" >> "$MOCK_CMD_LOG"
if [ "${1:-}" = "display" ] && [ "${2:-}" = "get-match-content-frame-rate-pref" ]; then
    val="1"
    [ -r "${MOCK_MCFR_FILE:-}" ] && read -r val < "$MOCK_MCFR_FILE" 2>/dev/null || true
    printf 'Match content frame rate type: %s\n' "$val"
elif [ "${1:-}" = "display" ] && [ "${2:-}" = "set-match-content-frame-rate-pref" ] && [ -n "${3:-}" ]; then
    [ -n "${MOCK_MCFR_FILE:-}" ] && printf '%s\n' "$3" > "$MOCK_MCFR_FILE"
fi
exit 0
EOF
    cat > "$TMP_ROOT/env/bin/getprop" <<'EOF'
#!/bin/sh
echo "stopped"
EOF
    chmod +x "$TMP_ROOT/env/bin/cmd" "$TMP_ROOT/env/bin/getprop"

    export DP_STATE_DIR="$TMP_ROOT/env/state"
    export DP_SYS_QUIRKS_FILE="$QUIRKS_CONF"
    export DP_SYS_DRM_STATUS="$TMP_ROOT/env/sys/drm/status"
    export DP_SYS_DRM_ENABLED="$TMP_ROOT/env/sys/drm/enabled"
    export DP_SYS_DRM_DPMS="$TMP_ROOT/env/sys/drm/dpms"
    export DP_EXT_CFG_FILE="$TMP_ROOT/env/state/config"
    export DP_EXT_STATE_FILE="$TMP_ROOT/env/app_files/state"
    export DP_SYS_TYPEC_PARTNER="$TMP_ROOT/env/sys/typec/port0-partner"
    export DP_SYS_HAS_DP="$TMP_ROOT/env/sys/has_dp"
    export DP_SYS_USB_DEV_DIR="$TMP_ROOT/env/sys/usb/devices"
    export DP_SYS_USB2_HUB_DRV="$TMP_ROOT/env/sys/usb/drivers/hub"
    export DP_DEBUGFS_ROOT="$TMP_ROOT/env/debugfs"
    export EXT_APP_FILES="$TMP_ROOT/env/app_files"
    export MOCK_CMD_LOG="$TMP_ROOT/env/cmd.log"
    export MOCK_MCFR_FILE="$TMP_ROOT/env/mock_mcfr"
    unset DP_MOCK_SF_POWER_MODE
    : > "$MOCK_CMD_LOG"

    # Zero-delay sleeps for fast deterministic unit execution
    export DP_PROBE_SLEEP_LIGHT=0
    export DP_PROBE_SLEEP_CRC=0
    export DP_CONFIRM_DELAY_FAST=0
    export DP_CONFIRM_DELAY_MED=0
    export DP_CONFIRM_DELAY_GRACE=0
    export DP_RETRAIN_HPD_OFF_SLEEP=0
    export DP_RETRAIN_SETTLE_STEP=0
    export DP_RETRAIN_POLL_ITERS=1
    export DP_RETRAIN_POLL_SLEEP=0
    export DP_VERIFY_SLEEP=0
    export DP_VERIFY_ZERO_SLEEP=0

    export PATH="$TMP_ROOT/env/bin:$PATH"
}

set_mock_dpcd() {
    local off="$1" val="$2"
    printf '%s: %s \n' "$off" "$val" > "$DP_DEBUGFS_ROOT/drm_dp/dpcd_regs/$off"
}

set_mock_dp_debug() {
    local state="$1" rate="$2" nlanes="$3" lcnt="$4" bw="$5" bpp="$6" res="$7"
    cat > "$DP_DEBUGFS_ROOT/drm_dp/dp_debug" <<EOF
	state=${state}
	link_rate=${rate}
	num_lanes=${nlanes}
	resolution=${res}
	pclock=497750KHz
	bpp=${bpp}
	test_req=unknown
	lane_count=${lcnt}
	bw_code=${bw}
	v_level=2
	p_level=0
EOF
}

set_mock_crc() {
    local sr="$1" dr="$2" sg="$3" dg="$4" sb="$5" db="$6"
    cat > "$DP_DEBUGFS_ROOT/drm_dp/crc" <<EOF
CRC_R: ${sr} ${dr}
CRC_G: ${sg} ${dg}
CRC_B: ${sb} ${db}
EOF
}

add_mock_usb() {
    local name="$1" vid="$2" pid="$3" cls="$4" prod="$5" ctrl="${6:-on}" rt="${7:-active}"
    local d="$DP_SYS_USB_DEV_DIR/$name"
    mkdir -p "$d/power"
    echo "$vid" > "$d/idVendor"
    echo "$pid" > "$d/idProduct"
    echo "$cls" > "$d/bDeviceClass"
    echo "$prod" > "$d/product"
    echo "$ctrl" > "$d/power/control"
    echo "2000" > "$d/power/autosuspend_delay_ms"
    echo "$rt" > "$d/power/runtime_status"
}

load_guard() {
    SHENG_DP_GUARD_SOURCE_ONLY=1
    # shellcheck disable=SC1090
    . "$GUARD_SH"
}

# ===========================================================================
echo "=== Test 0: Syntax check on all owned shell scripts ==="
for f in "$GUARD_SH" "$DAEMON_SH" "$DOCK_CTL" "$DP_FIX_SH" "$SHENG_DIR/init/preseed_magisk_modules.sh"; do
    sh -n "$f"
    assert_rc "sh -n $(basename "$f")" "$?" 0
done

# ===========================================================================
echo "=== Archetype 1: Realtek 00-E0-4C 2Ln HBR3 branch (Dp1.4, VIA 2109:8822, non-matching non-zero Sink CRC) ==="
reset_mock_env
set_mock_dp_debug 0x20a5 810000 2 2 30 24 "2560x1440@120Hz"
set_mock_dpcd 0000 "14 1e c2 81 01 1d 01 81 38 2d 04 00 00 00 81 00 00 00 00 00"
set_mock_dpcd 0246 21
set_mock_dpcd 0060 01; set_mock_dpcd 0061 21; set_mock_dpcd 0090 ff
set_mock_dpcd 0202 77; set_mock_dpcd 0204 01
set_mock_dpcd 0210 00; set_mock_dpcd 0211 80; set_mock_dpcd 0212 00; set_mock_dpcd 0213 80
set_mock_dpcd 0400 00; set_mock_dpcd 0401 00; set_mock_dpcd 0402 00
set_mock_dpcd 0500 00; set_mock_dpcd 0501 e0; set_mock_dpcd 0502 4c
set_mock_dpcd 0503 44; set_mock_dpcd 0504 70; set_mock_dpcd 0505 31; set_mock_dpcd 0506 2e; set_mock_dpcd 0507 34; set_mock_dpcd 0508 00
set_mock_crc 8a10 3f99 12ab 44cd 99ef 7711
add_mock_usb 1-1.5 2109 8822 00 "USB Billboard Device"
add_mock_usb 2-1.2 0bda 8153 00 "USB 10/100/1000 LAN"

load_guard
probe_dock_identity
resolve_dock_quirks
apply_resolved_dp_knobs
assert_eq "Realtek OUI parsed" "$DOCK_OUI" "00-E0-4C"
assert_eq "Realtek DEVID parsed" "$DOCK_DEVID" "Dp1.4"
assert_eq "Realtek branch bit0=1" "$DPCD_IS_BRANCH" "1"
assert_eq "Canonical dock key uses Billboard" "$DOCK_KEY" "usb:2109:8822"
assert_eq "Realtek DSC disabled by default" "$EFF_DSC" "0"
assert_eq "Realtek 2Ln HBR3 max_pclk_khz=270000" "$EFF_MAX_PCLK_KHZ" "270000"
assert_eq "max_bw_code preserved at 30" "$(cat "$DP_DEBUGFS_ROOT/drm_dp/max_bw_code")" "30"
is_link_degraded; assert_rc "Realtek 2Ln HBR3 not degraded" "$?" 1
verify_recovered_link 64; assert_rc "Realtek non-matching non-zero Sink CRC passes" "$?" 0

# ===========================================================================
echo "=== Archetype 2: Xiaomi 2717:50bb quirk + Unknown Bridge DSC trial -> auto self-learning blacklist rollback ==="
reset_mock_env
set_mock_dp_debug 0x20a5 810000 2 2 30 24 "2560x1440@120Hz"
set_mock_dpcd 0000 "14 1e c2 81 01 1d 01 81 00 00 00 00 00 00 00 00 00 00 00 00"
set_mock_dpcd 0246 21
set_mock_dpcd 0060 01; set_mock_dpcd 0061 21; set_mock_dpcd 0090 01
set_mock_dpcd 0500 00; set_mock_dpcd 0501 e0; set_mock_dpcd 0502 4c
add_mock_usb 1-1.4 2717 50bb 00 "Xiaomi USB-C Hub"
load_guard
probe_dock_identity
resolve_dock_quirks
assert_eq "Xiaomi 2717:50bb canonical key" "$DOCK_KEY" "usb:2717:50bb"
assert_eq "Xiaomi 2717:50bb DSC forced 0" "$EFF_DSC" "0"
assert_eq "Xiaomi label matched" "$DOCK_LABEL" "Xiaomi-USBC-Dock"

# Part B: Unknown branch OUI AA-BB-CC defaults to dsc=0 -> trial-dsc -> fast fail -> learned blacklist dsc=0
reset_mock_env
set_mock_dp_debug 0x20a5 810000 2 2 30 24 "2560x1440@120Hz"
set_mock_dpcd 0000 "14 1e c2 81 01 05 01 81 00 00 00 00 00 00 00 00 00 00 00 00"
set_mock_dpcd 0246 21
set_mock_dpcd 0060 01; set_mock_dpcd 0061 21; set_mock_dpcd 0090 01
set_mock_dpcd 0500 aa; set_mock_dpcd 0501 bb; set_mock_dpcd 0502 cc
load_guard
probe_dock_identity
resolve_dock_quirks
assert_eq "Unknown branch key is oui:AA-BB-CC" "$DOCK_KEY" "oui:AA-BB-CC"
assert_eq "Unknown branch defaults to uncompressed dsc=0" "$EFF_DSC" "0"
publish_dock_profile

# User invokes CLI trial-dsc -> writes dsc=trial to learned quirks
sh "$DOCK_CTL" trial-dsc current >/dev/null
resolve_dock_quirks
assert_eq "CLI trial-dsc activates EFF_DSC=1" "$EFF_DSC" "1"
assert_eq "CLI trial-dsc activates EFF_DSC_TRIAL=1" "$EFF_DSC_TRIAL" "1"
assert_eq "CLI trial-dsc raises max_pclk_khz=675000" "$EFF_MAX_PCLK_KHZ" "675000"

# Simulate fast disconnect during DSC trial -> auto-blacklists dsc=0 and rolls back!
DSC_TRIAL_ACTIVE=1
DSC_TRIAL_KEY="$DOCK_KEY"
handle_dsc_trial_failure "fast_disconnect_while_plugged"
assert_eq "Rollback drops EFF_DSC=0" "$EFF_DSC" "0"
assert_eq "Rollback restores 2Ln uncompressed max_pclk_khz=270000" "$EFF_MAX_PCLK_KHZ" "270000"
assert_eq "Rollback writes dsc_feature_enable=0" "$(cat "$DP_DEBUGFS_ROOT/drm_dp/dsc_feature_enable")" "0"
assert_contains "Learned blacklist persisted" "$(cat "$DP_STATE_DIR/dock_learned_quirks.conf")" "oui:AA-BB-CC dsc=0"

# Re-resolve on future plug -> stays blacklisted dsc=0
resolve_dock_quirks
assert_eq "Future plug honors learned blacklist dsc=0" "$EFF_DSC" "0"

# Verify trial success path promotes dsc=1
DSC_TRIAL_ACTIVE=1
DSC_TRIAL_KEY="oui:11-22-33"
handle_dsc_trial_success
assert_contains "Passed DSC trial persisted as dsc=1" "$(cat "$DP_STATE_DIR/dock_learned_quirks.conf")" "oui:11-22-33 dsc=1"

# ===========================================================================
echo "=== Archetype 3: 4-Lane Direct Native DP Cable (4K60/2K144 uncompressed + DSC allowed + 4Ln lock check) ==="
reset_mock_env
set_mock_dp_debug 0x20a5 810000 4 4 30 24 "3840x2160@60Hz"
# bit0 of 0005 = 0 (direct native DP), 0001=1e (HBR3), 0002=c4 (4 lanes)
set_mock_dpcd 0000 "14 1e c4 81 01 00 01 81 00 00 00 00 00 00 00 00 00 00 00 00"
set_mock_dpcd 0246 21
set_mock_dpcd 0060 01; set_mock_dpcd 0061 21; set_mock_dpcd 0090 01
set_mock_dpcd 0400 00; set_mock_dpcd 0401 0c; set_mock_dpcd 0402 e7
load_guard
probe_dock_identity
resolve_dock_quirks
assert_eq "Direct DP branch=0" "$DPCD_IS_BRANCH" "0"
assert_eq "Direct DP 4 lanes expected" "$EXPECTED_LANES" "4"
assert_eq "Direct DP with DSC cap allows EFF_DSC=1" "$EFF_DSC" "1"
assert_eq "Direct DP with DSC gets max_pclk_khz=675000" "$EFF_MAX_PCLK_KHZ" "675000"

# Direct 4-lane HBR3 WITHOUT DSC capability (uncompressed 4K60/2K144 MUST NOT be capped to 270000!)
set_mock_dpcd 0060 00
probe_dock_identity
resolve_dock_quirks
assert_eq "Direct DP no-DSC -> EFF_DSC=0" "$EFF_DSC" "0"
assert_eq "Direct 4Ln HBR3 uncompressed max_pclk_khz=540000 (1080MHz)" "$EFF_MAX_PCLK_KHZ" "540000"

# Direct 4-lane HBR2 uncompressed -> 360000 (720MHz >= 594MHz 4K60 & 584MHz 2K144!)
set_mock_dpcd 0000 "12 14 c4 81 01 00 01 81 00 00 00 00 00 00 00 00 00 00 00 00"
set_mock_dp_debug 0x20a5 540000 4 4 20 24 "3840x2160@60Hz"
probe_dock_identity
resolve_dock_quirks
assert_eq "Direct 4Ln HBR2 uncompressed max_pclk_khz=360000 (720MHz)" "$EFF_MAX_PCLK_KHZ" "360000"
is_link_degraded; assert_rc "Direct 4Ln HBR2 healthy" "$?" 1

# 4-lane lock check catches Lane 2/3 drop in DPCD 0x0203
check_dpcd_lane_lock 77 77 01 4; assert_eq "4Ln lock healthy (77/77/01)" "$DP_LANE_LOCK_OK" "1"
check_dpcd_lane_lock 77 70 01 4; assert_eq "4Ln lock catches Lane 2 unlock (77/70/01)" "$DP_LANE_LOCK_OK" "0"

# 4-lane cable that degraded to 2 lanes is flagged degraded
set_mock_dp_debug 0x20a5 540000 4 2 20 24 "1920x1080@60Hz"
read_dp_debug_snapshot
is_link_degraded; assert_rc "4Ln cable collapsed to 2Ln flagged degraded" "$?" 0

# ===========================================================================
echo "=== Archetype 4: DP 1.2 HBR2-only & DP 1.1 HBR-only docks (ZERO false retrains!) ==="
reset_mock_env
set_mock_dp_debug 0x20a5 540000 2 2 20 24 "2560x1440@60Hz"
set_mock_dpcd 0000 "12 14 c2 01 01 05 01 81 00 00 00 00 00 00 00 00 00 00 00 00"
set_mock_dpcd 0246 21
set_mock_dpcd 0500 00; set_mock_dpcd 0501 1c; set_mock_dpcd 0502 f8
load_guard
probe_dock_identity
resolve_dock_quirks
apply_resolved_dp_knobs
assert_eq "DP 1.2 HBR2 sink expected_bw=20" "$EXPECTED_MAX_BW_CODE" "20"
assert_eq "DP 1.2 HBR2 2Ln max_pclk_khz=180000" "$EFF_MAX_PCLK_KHZ" "180000"
assert_eq "DP 1.2 max_bw_code STILL 30 (no RBR-1Ln trap)" "$(cat "$DP_DEBUGFS_ROOT/drm_dp/max_bw_code")" "30"
is_link_degraded; assert_rc "DP 1.2 HBR2 dock at bw=20 NOT degraded" "$?" 1

# DP 1.1 HBR-only dock (bw=10) at bw=10 MUST NOT false-trigger retrain!
set_mock_dp_debug 0x20a5 270000 2 2 10 24 "1920x1080@60Hz"
set_mock_dpcd 0000 "11 0a c2 01 01 05 01 81 00 00 00 00 00 00 00 00 00 00 00 00"
probe_dock_identity
resolve_dock_quirks
assert_eq "DP 1.1 HBR expected_bw=10" "$EXPECTED_MAX_BW_CODE" "10"
assert_eq "DP 1.1 HBR 2Ln max_pclk_khz=90000" "$EFF_MAX_PCLK_KHZ" "90000"
is_link_degraded; assert_rc "DP 1.1 HBR dock at bw=10 NOT degraded" "$?" 1

# Real collapse to RBR (bw=6) on HBR2 dock IS flagged degraded
set_mock_dp_debug 0x20a5 162000 2 2 6 24 "1280x720@60Hz"
set_mock_dpcd 0000 "12 14 c2 01 01 05 01 81 00 00 00 00 00 00 00 00 00 00 00 00"
probe_dock_identity
resolve_dock_quirks
is_link_degraded; assert_rc "DP 1.2 HBR2 dock collapsed to RBR IS degraded" "$?" 0

# ===========================================================================
echo "=== Archetype 5: No-Sink-CRC bridge (DPCD 0x0246 bit5 == 0 / Lontium C8-A9-13) ==="
reset_mock_env
set_mock_dp_debug 0x20a5 540000 2 2 20 24 "1920x1080@60Hz"
set_mock_dpcd 0000 "12 14 c2 01 01 05 01 81 00 00 00 00 00 00 00 00 00 00 00 00"
set_mock_dpcd 0246 00
set_mock_dpcd 0202 77; set_mock_dpcd 0204 01
set_mock_dpcd 0210 00; set_mock_dpcd 0211 80; set_mock_dpcd 0212 00; set_mock_dpcd 0213 80
set_mock_dpcd 0500 c8; set_mock_dpcd 0501 a9; set_mock_dpcd 0502 13
# Kernel dp_debug_read_crc unconditionally returns sink=0000 when 0246 bit5==0!
set_mock_crc 4a21 0000 5b32 0000 6c43 0000
load_guard
probe_dock_identity
resolve_dock_quirks
assert_eq "0246=00 detected TEST_CRC_SUPPORTED=0" "$DPCD_TEST_CRC_SUPPORTED" "0"
assert_eq "EFF_SINK_CRC=0" "$EFF_SINK_CRC" "0"
is_sink_black_confirmed 1; assert_rc "No-Sink-CRC bridge with sink=0000 + clean lock is HEALTHY (zero false fault)" "$?" 1
verify_recovered_link 64; assert_rc "No-Sink-CRC bridge passes verify_recovered_link" "$?" 0

# Now inject real lane unlock (0202=70) -> MUST STILL detect fault!
set_mock_dpcd 0202 70
is_sink_black_confirmed 0; assert_rc "No-Sink-CRC bridge STILL catches lane unlock (0202=70)" "$?" 0

# Now restore lock, inject high symbol errors (L0err=512 -> 0211=0x82, 0210=0x00) -> MUST catch fault!
set_mock_dpcd 0202 77
set_mock_dpcd 0210 00; set_mock_dpcd 0211 82
is_sink_black_confirmed 0; assert_rc "No-Sink-CRC bridge STILL catches L0err=512 flood" "$?" 0

# ===========================================================================
echo "=== Archetype 6: Defective Lane-0 high symbol-error black-screen failsafe ==="
reset_mock_env
set_mock_dp_debug 0x20a5 810000 2 2 30 24 "2560x1440@120Hz"
set_mock_dpcd 0000 "14 1e c2 81 01 1d 01 81 00 00 00 00 00 00 00 00 00 00 00 00"
set_mock_dpcd 0246 21
set_mock_dpcd 0202 77; set_mock_dpcd 0204 01
# L0err = 0x10ff = 4351 (0211=0x90, 0210=0xff), Sink CRC=0000
set_mock_dpcd 0210 ff; set_mock_dpcd 0211 90; set_mock_dpcd 0212 00; set_mock_dpcd 0213 80
set_mock_crc 8a10 0000 12ab 0000 99ef 0000
load_guard
PLUG_RETRAIN_DONE=0; PLUG_RECOVERY_COUNT=0; LAST_RECOVERY_EPOCH=0; PLUG_STEPDOWN_LOCKED=0
probe_dock_identity
resolve_dock_quirks
is_sink_black_confirmed 0; assert_rc "Defective Lane-0 L0err=4351 + Sink=0000 confirmed black" "$?" 0
recover_black_dp_link "$LAST_L0_ERR" "$LAST_L1_ERR" "$LAST_CRC_SUMMARY"
assert_rc "Unrecoverable defective lane returns 1" "$?" 1
assert_eq "Display 0 power-reset 0 invoked (failsafe)" "$(grep -c 'display power-reset 0' "$MOCK_CMD_LOG")" "1"
assert_eq "dp_link_fault stays latched when unrecoverable" "$([ -f "$DP_STATE_DIR/dp_link_fault" ] && echo 1 || echo 0)" "1"
assert_eq "dp_stabilizing cleared after ladder" "$([ -f "$DP_STATE_DIR/dp_stabilizing" ] && echo 1 || echo 0)" "0"
assert_eq "RBR step wrote discrete max_lclk_khz=162000" "$(cat "$DP_DEBUGFS_ROOT/drm_dp/max_lclk_khz")" "162000"
assert_eq "max_bw_code STILL 30 after recovery" "$(cat "$DP_DEBUGFS_ROOT/drm_dp/max_bw_code")" "30"

# ===========================================================================
echo "=== Archetype 7: Universal USB3 active NIC (carrier==1) & SSD preservation vs idle NIC quiesce ==="
reset_mock_env
load_guard
# Case A: Idle USB3 NIC (carrier=0) + USB2 HID on usb1
add_mock_usb 1-1.2 05ac 024f 00 "Keyboard HID" on active
add_mock_usb 2-1 2109 0822 09 "USB3 Hub" on active
add_mock_usb 2-1.2 0bda 8153 00 "USB 10/100/1000 LAN" on active
mkdir -p "$DP_SYS_USB_DEV_DIR/2-1.2/2-1.2:1.0/net/eth0"
echo 0 > "$DP_SYS_USB_DEV_DIR/2-1.2/2-1.2:1.0/net/eth0/carrier"

enable_idle_usb3_autosuspend 500
assert_eq "Idle USB3 NIC switched to power/control=auto" "$(cat "$DP_SYS_USB_DEV_DIR/2-1.2/power/control")" "auto"
assert_eq "USB1 HID untouched (stays on)" "$(cat "$DP_SYS_USB_DEV_DIR/1-1.2/power/control")" "on"
has_active_or_non_nic_usb3_device; assert_rc "Only idle NIC on usb2 -> safe to quiesce/unbind" "$?" 1

# Case B: Active wired Ethernet (carrier=1) -> MUST preserve 5Gbps!
echo on > "$DP_SYS_USB_DEV_DIR/2-1.2/power/control"
echo 1 > "$DP_SYS_USB_DEV_DIR/2-1.2/2-1.2:1.0/net/eth0/carrier"
enable_idle_usb3_autosuspend 500
assert_eq "Active carrier=1 Ethernet stays power/control=on" "$(cat "$DP_SYS_USB_DEV_DIR/2-1.2/power/control")" "on"
has_active_or_non_nic_usb3_device; assert_rc "Active carrier=1 Ethernet preserves usb2 hub" "$?" 0

# Case C: Idle NIC + USB3 NVMe SSD attached -> MUST preserve 5Gbps hub for SSD!
echo 0 > "$DP_SYS_USB_DEV_DIR/2-1.2/2-1.2:1.0/net/eth0/carrier"
add_mock_usb 2-1.3 0bda 9210 00 "USB3 NVMe Enclosure" on active
has_active_or_non_nic_usb3_device; assert_rc "USB3 NVMe SSD preserves usb2 hub" "$?" 0

# ===========================================================================
echo "=== Archetype 8: Dynamic Mode Selection across 4K, 2K, 1080p, Ultrawide & Synthetic Mode Filter ==="
SHENG_EXTDISPLAY_SOURCE_ONLY=1
# shellcheck disable=SC1090
. "$DAEMON_SH"

# 8a: 4K60 TV with 4096x2160 cinema + 3840x2160 default + synthetic parentModeId=501 duplicates
MOCK_4K='  DisplayDeviceInfo{"LG4KTV": uniqueId="local:999", 3840 x 2160, modeId 501, renderFrameRate 60.0, defaultModeId 501, supportedModes [{id=500, parentModeId=-1, flags=, FLAG_SIZE_OVERRIDE, width=4096, height=2160, fps=60.0}, {id=501, parentModeId=-1, flags=, FLAG_SIZE_OVERRIDE, width=3840, height=2160, fps=60.0}, {id=502, parentModeId=-1, flags=, FLAG_SIZE_OVERRIDE, width=3840, height=2160, fps=30.0}, {id=503, parentModeId=-1, flags=, FLAG_SIZE_OVERRIDE, width=1920, height=1080, fps=120.0}, {id=504, parentModeId=501, flags=, FLAG_SIZE_OVERRIDE, width=2560, height=1600, fps=60.0}]}'
OUT_4K=$(printf '%s\n' "$MOCK_4K" | parse_dumpsys_display_ext 14 auto)
assert_contains "4K TV auto picks native 3840x2160@60 (not 4096 cinema)" "$OUT_4K" "MATCH=501 3840 2160 60.0 60 501"
case "$OUT_4K" in
    *"2560x1600"*) assert_eq "Synthetic parentModeId=501 filtered out" "present" "absent" ;;
    *) assert_eq "Synthetic parentModeId=501 filtered out" "absent" "absent" ;;
esac

# 8b: 4K30-only defaultMode on capped dock with smooth 2560x1440@60 -> auto picks 2560x1440@60
MOCK_4K30='  DisplayDeviceInfo{"Dell4K": uniqueId="local:998", 3840 x 2160, modeId 601, renderFrameRate 30.0, defaultModeId 601, supportedModes [{id=601, parentModeId=-1, flags=, FLAG_SIZE_OVERRIDE, width=3840, height=2160, fps=30.0}, {id=602, parentModeId=-1, flags=, FLAG_SIZE_OVERRIDE, width=2560, height=1440, fps=60.0}, {id=603, parentModeId=-1, flags=, FLAG_SIZE_OVERRIDE, width=1920, height=1080, fps=60.0}]}'
OUT_4K30=$(printf '%s\n' "$MOCK_4K30" | parse_dumpsys_display_ext 14 auto)
assert_contains "4K30-capped dock auto picks smooth 2560x1440@60" "$OUT_4K30" "MATCH=602 2560 1440 60.0 60 601"

# 8c: Ultrawide 3440x1440@144 (defaultMode=60Hz) -> auto picks 144Hz; explicit 3440x1440@60 picks 60Hz
MOCK_UW='  DisplayDeviceInfo{"MiUW34": uniqueId="local:997", 3440 x 1440, modeId 701, renderFrameRate 60.0, defaultModeId 701, supportedModes [{id=701, parentModeId=-1, flags=, width=3440, height=1440, fps=60.0}, {id=702, parentModeId=-1, flags=, width=3440, height=1440, fps=144.0}, {id=703, parentModeId=-1, flags=, width=2560, height=1080, fps=120.0}]}'
OUT_UW_AUTO=$(printf '%s\n' "$MOCK_UW" | parse_dumpsys_display_ext 14 auto)
OUT_UW_60=$(printf '%s\n' "$MOCK_UW" | parse_dumpsys_display_ext 14 "3440x1440@60")
assert_contains "Ultrawide auto promotes to 3440x1440@144" "$OUT_UW_AUTO" "MATCH=702 3440 1440 144.0 144 701"
assert_contains "Ultrawide explicit target_mode=3440x1440@60" "$OUT_UW_60" "MATCH=701 3440 1440 60.0 60 701"

# 8d: 1080p@60 conference projector when saved target_mode=2560x1440@120 -> graceful auto fallback!
MOCK_1080='  DisplayDeviceInfo{"EpsonProj": uniqueId="local:996", 1920 x 1080, modeId 801, renderFrameRate 60.0, defaultModeId 801, supportedModes [{id=801, parentModeId=-1, flags=, width=1920, height=1080, fps=60.0}, {id=802, parentModeId=-1, flags=, width=1280, height=720, fps=60.0}]}'
OUT_1080=$(printf '%s\n' "$MOCK_1080" | parse_dumpsys_display_ext 14 "2560x1440@120")
assert_contains "1080p projector gracefully falls back from saved 2560x1440@120" "$OUT_1080" "MATCH=801 1920 1080 60.0 60 801"

# ===========================================================================
echo "=== Archetype 9: Kernel Safety Invariants (DPCD sim-mode guard, lclk set, sheng-dock-ctl CLI) ==="
reset_mock_env
load_guard
# DPCD sim-mode safety: >=6 byte / malformed offsets MUST be rejected!
dpcd_read_byte_mounted "$DP_DEBUGFS_ROOT/drm_dp/dpcd" "0x0202"; assert_rc "DPCD rejects 0x0202 (6B sim trap)" "$?" 1
dpcd_read_byte_mounted "$DP_DEBUGFS_ROOT/drm_dp/dpcd" "0202 10"; assert_rc "DPCD rejects '0202 10' (7B sim trap)" "$?" 1
dpcd_read_byte_mounted "$DP_DEBUGFS_ROOT/drm_dp/dpcd" "202"; assert_rc "DPCD rejects 3-char offset" "$?" 1

# Verify every logged dpcd write across mock runs is strictly 4 hex chars
BAD_DPCD=0
if [ -r "$DP_DEBUGFS_ROOT/dpcd_writes.log" ]; then
    while IFS= read -r w; do
        case "$w" in
            [0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F]) ;;
            *) BAD_DPCD=$((BAD_DPCD + 1)) ;;
        esac
    done < "$DP_DEBUGFS_ROOT/dpcd_writes.log"
fi
assert_eq "Zero unsafe DPCD writes logged" "$BAD_DPCD" "0"

# Discrete lclk sanitization (prevents RBR-1Ln fallback)
assert_eq "sanitize_lclk_khz(400000)->540000" "$(sanitize_lclk_khz 400000)" "540000"
assert_eq "sanitize_lclk_khz(100000)->162000" "$(sanitize_lclk_khz 100000)" "162000"
assert_eq "sanitize_lclk_khz(999999)->810000" "$(sanitize_lclk_khz 999999)" "810000"

# CLI validation & end-to-end checks
set_mock_dp_debug 0x20a5 810000 2 2 30 24 "2560x1440@120Hz"
set_mock_dpcd 0000 "14 1e c2 81 01 1d 01 81 00 00 00 00 00 00 00 00 00 00 00 00"
set_mock_dpcd 0500 00; set_mock_dpcd 0501 e0; set_mock_dpcd 0502 4c
probe_dock_identity; resolve_dock_quirks; publish_dock_profile

CLI_ST=$(sh "$DOCK_CTL" status)
assert_contains "CLI status prints OUI=00-E0-4C" "$CLI_ST" "OUI=00-E0-4C"
CLI_Q=$(sh "$DOCK_CTL" quirks)
assert_contains "CLI quirks highlights matched Realtek rule" "$CLI_Q" "* oui:00-E0-4C"
sh "$DOCK_CTL" set current max_rate_khz=400000 >/dev/null 2>&1
assert_rc "CLI rejects non-standard max_rate_khz=400000" "$?" 1
sh "$DOCK_CTL" set current max_rate_khz=540000 hdcp=0 >/dev/null
assert_rc "CLI accepts valid set current max_rate_khz=540000 hdcp=0" "$?" 0
assert_contains "CLI persisted override in learned file" "$(cat "$DP_STATE_DIR/dock_learned_quirks.conf")" "max_rate_khz=540000"
sh "$DOCK_CTL" reset-learned all >/dev/null
assert_eq "CLI reset-learned removes learned file" "$([ -e "$DP_STATE_DIR/dock_learned_quirks.conf" ] && echo 1 || echo 0)" "0"
sh "$DOCK_CTL" modes set 2560x1440@60 >/dev/null
assert_contains "CLI modes set writes target_mode=2560x1440@60 to cmd" "$(cat "$EXT_APP_FILES/cmd")" "target_mode=2560x1440@60"

# ===========================================================================
echo "=== Archetype 10: QA Pass-1 Regressions (DPCD race/lock, Android 16 defaultModeId mutation, 30bpp/0000 CRC) ==="
reset_mock_env
load_guard

# 10a: DPCD prefix validation rejects garbled cross-register reads (e.g. 0211 returned when 0202 requested)
printf '0211: 80 \n' > "$DP_DEBUGFS_ROOT/drm_dp/dpcd_regs/0202"
dpcd_read_byte_mounted "$DP_DEBUGFS_ROOT/drm_dp/dpcd" "0202" >/dev/null 2>&1
assert_rc "DPCD prefix check rejects garbled 0211 response for 0202" "$?" 1
printf '0204: 01 \n' > "$DP_DEBUGFS_ROOT/drm_dp/dpcd_regs/0000"
dpcd_read_block00_mounted "$DP_DEBUGFS_ROOT/drm_dp/dpcd" >/dev/null 2>&1
assert_rc "DPCD block00 prefix check rejects garbled 0204 response" "$?" 1

# 10b: Shared atomic debugfs lock reclaims stale dead-PID lock and releases cleanly
mkdir -p "$DP_STATE_DIR/.dp_debugfs.lock"
echo "999999" > "$DP_STATE_DIR/.dp_debugfs.lock/pid"
open_dp_debugfs
assert_rc "Shared debugfs lock reclaims dead-PID stale lock" "$?" 0
assert_eq "Live lock holds current PID" "$(cat "$DP_STATE_DIR/.dp_debugfs.lock/pid")" "$$"
close_dp_debugfs
assert_eq "Shared debugfs lock removed cleanly on close" "$([ -e "$DP_STATE_DIR/.dp_debugfs.lock" ] && echo 1 || echo 0)" "0"

# 10c: Android 16 mutated defaultModeId == userPreferredModeId (1920x1080@60 -> auto restores 2560x1440@120!)
MOCK_MUTATED_2K='  DisplayDeviceInfo{"R27Q71": uniqueId="local:4634323354681304837", 1920 x 1080, modeId 521, renderFrameRate 60.000004, defaultModeId 521, userPreferredModeId 521, supportedModes [{id=518, parentModeId=-1, flags=, FLAG_SIZE_OVERRIDE, width=2560, height=1440, fps=60.000004}, {id=519, parentModeId=-1, flags=, FLAG_SIZE_OVERRIDE, width=2560, height=1440, fps=120.00001}, {id=520, parentModeId=-1, flags=, FLAG_SIZE_OVERRIDE, width=1920, height=1080, fps=120.00001}, {id=521, parentModeId=-1, flags=, FLAG_SIZE_OVERRIDE, width=1920, height=1080, fps=60.000004}]}'
OUT_MUT_2K=$(printf '%s\n' "$MOCK_MUTATED_2K" | parse_dumpsys_display_ext 14 auto)
assert_contains "Auto ignores mutated defaultModeId=521 & restores 2560x1440@120" "$OUT_MUT_2K" "MATCH=519 2560 1440 120.00001 120 521"

MOCK_MUTATED_4K='  DisplayDeviceInfo{"LG4KTV": uniqueId="local:999", 1920 x 1080, modeId 503, renderFrameRate 60.0, defaultModeId 503, userPreferredModeId 503, supportedModes [{id=500, parentModeId=-1, flags=, width=4096, height=2160, fps=60.0}, {id=501, parentModeId=-1, flags=, width=3840, height=2160, fps=60.0}, {id=503, parentModeId=-1, flags=, width=1920, height=1080, fps=60.0}]}'
OUT_MUT_4K=$(printf '%s\n' "$MOCK_MUTATED_4K" | parse_dumpsys_display_ext 14 auto)
assert_contains "4K TV mutated defaultModeId=503 -> auto restores 3840x2160@60 (not 4096)" "$OUT_MUT_4K" "MATCH=501 3840 2160 60.0 60 503"

# 10d: All-zero matching frame (0000/0000) & Realtek branch 1080p@60 30bpp Sink=0000 (clean lock, 0 err)
reset_mock_env
set_mock_dp_debug 0x20a5 810000 2 2 30 30 "1920x1080@60Hz"
set_mock_dpcd 0000 "14 1e c2 81 01 1d 01 81 00 00 00 00 00 00 00 00 00 00 00 00"
set_mock_dpcd 0246 21
set_mock_dpcd 0202 77; set_mock_dpcd 0204 01
set_mock_dpcd 0210 00; set_mock_dpcd 0211 80; set_mock_dpcd 0212 00; set_mock_dpcd 0213 80
set_mock_dpcd 0500 00; set_mock_dpcd 0501 e0; set_mock_dpcd 0502 4c
load_guard
probe_dock_identity; resolve_dock_quirks

set_mock_crc 0000 0000 0000 0000 0000 0000
is_sink_black_confirmed 0; assert_rc "Healthy all-zero black frame (0000/0000, lock=77/01, err=0) NOT flagged" "$?" 1

set_mock_crc 71DC 0000 E3B1 0000 6ED9 0000
is_sink_black_confirmed 0; assert_rc "Realtek branch 1080p60 30bpp (R=71DC/0000, lock=77/01, err=0) NOT flagged" "$?" 1
verify_recovered_link 64; assert_rc "Realtek branch 1080p60 30bpp passes verify_recovered_link" "$?" 0

# Realtek branch at 30bpp MUST still catch real lane unlock or high symbol errors!
set_mock_dpcd 0202 70
is_sink_black_confirmed 0; assert_rc "Branch 30bpp STILL catches lane unlock (0202=70)" "$?" 0
set_mock_dpcd 0202 77; set_mock_dpcd 0210 00; set_mock_dpcd 0211 82
is_sink_black_confirmed 0; assert_rc "Branch 30bpp STILL catches L0err=512 flood" "$?" 0

# Realtek branch at 24bpp with non-zero src & zero sink MUST still catch genuine black screen!
set_mock_dp_debug 0x20a5 810000 2 2 30 24 "2560x1440@120Hz"
set_mock_dpcd 0210 00; set_mock_dpcd 0211 80
set_mock_crc 71DC 0000 E3B1 0000 6ED9 0000
is_sink_black_confirmed 0; assert_rc "Branch 24bpp genuine black screen (R=71DC/0000) STILL caught" "$?" 0

# ===========================================================================
echo "=== Archetype 11: Smart match-content-frame-rate-pref (mcfr) DP Active-Power Sync ==="
reset_mock_env
load_guard

# 11a: DP connected + enabled + dpms=On + MODE=extend -> locks mcfr=0 and saves prev=1
is_dp_actively_lit; assert_rc "DP connected+enabled+dpms=On is actively lit" "$?" 0
sync_mcfr_for_dp_power
assert_eq "DP lit locks mcfr=0" "$(cat "$MOCK_MCFR_FILE")" "0"
assert_eq "prev_mcfr saved as 1" "$(cat "$DP_STATE_DIR/prev_mcfr")" "1"

# 11b: Steady-state wakeup with unchanged lit state performs ZERO cmd forks
CMD_CNT_BEFORE=$(wc -l < "$MOCK_CMD_LOG" | tr -d ' ')
sync_mcfr_for_dp_power
CMD_CNT_AFTER=$(wc -l < "$MOCK_CMD_LOG" | tr -d ' ')
assert_eq "Steady-state unchanged lit DP issues 0 extra cmd forks" "$CMD_CNT_AFTER" "$CMD_CNT_BEFORE"

# 11c: DP connected + dpms=Off -> restores mcfr=1 so internal Display 0 can downclock
echo "Off" > "$DP_SYS_DRM_DPMS"
is_dp_actively_lit; assert_rc "DP dpms=Off is NOT actively lit" "$?" 1
sync_mcfr_for_dp_power
assert_eq "DP dpms=Off restores mcfr=1" "$(cat "$MOCK_MCFR_FILE")" "1"

# 11d: DP transitions back dpms=Off -> On -> re-locks mcfr=0 immediately!
echo "On" > "$DP_SYS_DRM_DPMS"
is_dp_actively_lit; assert_rc "DP dpms=On is actively lit again" "$?" 0
sync_mcfr_for_dp_power
assert_eq "DP dpms=Off->On re-locks mcfr=0 immediately" "$(cat "$MOCK_MCFR_FILE")" "0"

# 11e: DP connected + enabled=disabled -> restores mcfr=1, then re-enabling re-locks mcfr=0
echo "disabled" > "$DP_SYS_DRM_ENABLED"
is_dp_actively_lit; assert_rc "DP enabled=disabled is NOT actively lit" "$?" 1
sync_mcfr_for_dp_power
assert_eq "DP enabled=disabled restores mcfr=1" "$(cat "$MOCK_MCFR_FILE")" "1"
echo "enabled" > "$DP_SYS_DRM_ENABLED"
sync_mcfr_for_dp_power
assert_eq "DP enabled=disabled->enabled re-locks mcfr=0" "$(cat "$MOCK_MCFR_FILE")" "0"

# 11f: SM8550 QTI SDM MODE=disabled (sysfs stays connected/enabled/On while DP is disabled!)
echo "MODE=disabled" > "$DP_EXT_CFG_FILE"
is_dp_actively_lit; assert_rc "SM8550 MODE=disabled is NOT actively lit even with sysfs On" "$?" 1
sync_mcfr_for_dp_power
assert_eq "SM8550 MODE=disabled restores mcfr=1" "$(cat "$MOCK_MCFR_FILE")" "1"
CMD_CNT_BEFORE=$(wc -l < "$MOCK_CMD_LOG" | tr -d ' ')
sync_mcfr_for_dp_power
CMD_CNT_AFTER=$(wc -l < "$MOCK_CMD_LOG" | tr -d ' ')
assert_eq "Steady-state unchanged MODE=disabled issues 0 extra cmd forks" "$CMD_CNT_AFTER" "$CMD_CNT_BEFORE"
# Transition back MODE=disabled -> external_only (with stale SF powerMode=Off cached!) -> immediately re-locks mcfr=0
DP_SF_POWER_MODE="Off"
echo "MODE=external_only" > "$DP_EXT_CFG_FILE"
sync_mcfr_for_dp_power
assert_eq "MODE=disabled->external_only clears stale SF Off and re-locks mcfr=0" "$(cat "$MOCK_MCFR_FILE")" "0"

# 11g: Direct cmd display power-off (SurfaceFlinger powerMode=Off while MODE=extend & sysfs On)
echo "MODE=extend" > "$DP_EXT_CFG_FILE"
DP_MOCK_SF_POWER_MODE="Off"
refresh_dp_sf_power_state
is_dp_actively_lit; assert_rc "SurfaceFlinger powerMode=Off is NOT actively lit" "$?" 1
sync_mcfr_for_dp_power
assert_eq "SurfaceFlinger powerMode=Off restores mcfr=1" "$(cat "$MOCK_MCFR_FILE")" "1"
DP_MOCK_SF_POWER_MODE="On"
refresh_dp_sf_power_state
sync_mcfr_for_dp_power
assert_eq "SurfaceFlinger powerMode=On re-locks mcfr=0" "$(cat "$MOCK_MCFR_FILE")" "0"
unset DP_MOCK_SF_POWER_MODE

# 11h: DP disconnected while Type-C dock remains plugged -> restores mcfr=1
echo "disconnected" > "$DP_SYS_DRM_STATUS"
is_dp_actively_lit; assert_rc "DP disconnected is NOT actively lit" "$?" 1
sync_mcfr_for_dp_power
assert_eq "DP disconnected (dock still plugged) restores mcfr=1" "$(cat "$MOCK_MCFR_FILE")" "1"

# 11i: Preserves user preference prev_mcfr=2 across lit/off transitions
reset_mock_env
echo "2" > "$MOCK_MCFR_FILE"
load_guard
sync_mcfr_for_dp_power
assert_eq "DP lit locks mcfr=0 when user prev=2" "$(cat "$MOCK_MCFR_FILE")" "0"
assert_eq "prev_mcfr persisted as 2" "$(cat "$DP_STATE_DIR/prev_mcfr")" "2"
echo "Off" > "$DP_SYS_DRM_DPMS"
sync_mcfr_for_dp_power
assert_eq "DP dpms=Off restores user prev_mcfr=2" "$(cat "$MOCK_MCFR_FILE")" "2"

# 11j: Gate-4 Regression — MODE=disabled + live SF powerMode=On (ShellDesktopMode re-enabled Display 19!)
# MUST keep mcfr=0 locked so external 2K@120Hz DP NEVER degrades to 60Hz!
reset_mock_env
load_guard
DP_MOCK_SF_POWER_MODE="On"
echo "MODE=external_only" > "$DP_EXT_CFG_FILE"
printf 'mode=external_only\nenabled=1\nstate=ON\nts=100\n' > "$DP_EXT_STATE_FILE"
reconcile_dp_power_and_mcfr 1
assert_eq "Initial external_only + SF=On locks mcfr=0" "$(cat "$MOCK_MCFR_FILE")" "0"

echo "MODE=disabled" > "$DP_EXT_CFG_FILE"
printf 'mode=disabled\nenabled=1\nstate=ON\nts=101\n' > "$DP_EXT_STATE_FILE"
reconcile_dp_power_and_mcfr 0
is_dp_actively_lit; assert_rc "MODE=disabled + live SF powerMode=On stays actively lit" "$?" 0
assert_eq "MODE=disabled + live SF powerMode=On keeps mcfr=0 locked (no 120->60Hz drop)" "$(cat "$MOCK_MCFR_FILE")" "0"
assert_eq "MCFR_PENDING_SETTLE cleared once state updated" "$MCFR_PENDING_SETTLE" "0"

# 11k: Fallback check — MODE=disabled + empty SF + state file explicitly enabled=1/state=ON keeps mcfr=0
unset DP_MOCK_SF_POWER_MODE
DP_SF_POWER_MODE=""
is_dp_actively_lit; assert_rc "MODE=disabled + empty SF + state=ON stays actively lit" "$?" 0
printf 'mode=disabled\nenabled=0\nstate=OFF\nts=102\n' > "$DP_EXT_STATE_FILE"
is_dp_actively_lit; assert_rc "MODE=disabled + empty SF + state=OFF is NOT actively lit" "$?" 1

# 11l: Mid-tick lost-wakeup guard — reconcile_dp_power_and_mcfr 0 before sleep catches config/state change immediately
reset_mock_env
load_guard
DP_MOCK_SF_POWER_MODE="On"
echo "MODE=extend" > "$DP_EXT_CFG_FILE"
printf 'mode=extend\nenabled=1\nstate=ON\nts=200\n' > "$DP_EXT_STATE_FILE"
reconcile_dp_power_and_mcfr 1
assert_eq "Baseline extend + SF=On locks mcfr=0" "$(cat "$MOCK_MCFR_FILE")" "0"
# Unchanged steady state -> 0 cmd forks
CMD_CNT_BEFORE=$(wc -l < "$MOCK_CMD_LOG" | tr -d ' ')
reconcile_dp_power_and_mcfr 0
CMD_CNT_AFTER=$(wc -l < "$MOCK_CMD_LOG" | tr -d ' ')
assert_eq "reconcile_dp_power_and_mcfr 0 unchanged issues 0 extra cmd forks" "$CMD_CNT_AFTER" "$CMD_CNT_BEFORE"
# Simulate config+state changing to MODE=disabled & SF going Off while a steady-state tick ran
echo "MODE=disabled" > "$DP_EXT_CFG_FILE"
printf 'mode=disabled\nenabled=0\nstate=OFF\nts=201\n' > "$DP_EXT_STATE_FILE"
DP_MOCK_SF_POWER_MODE="Off"
reconcile_dp_power_and_mcfr 0
assert_eq "Mid-tick MODE=disabled + SF=Off immediately restores mcfr=1 before sleep" "$(cat "$MOCK_MCFR_FILE")" "1"
# Simulate MODE=disabled -> external_only while SF is still momentarily Off -> proactively re-locks mcfr=0!
echo "MODE=external_only" > "$DP_EXT_CFG_FILE"
reconcile_dp_power_and_mcfr 0
assert_eq "MODE=disabled->external_only proactively re-locks mcfr=0 before SF On" "$(cat "$MOCK_MCFR_FILE")" "0"
unset DP_MOCK_SF_POWER_MODE

echo ""
echo "========================================"
echo "TOTAL: PASS=${PASS_CNT} FAIL=${FAIL_CNT}"
echo "========================================"
[ "$FAIL_CNT" -eq 0 ]
