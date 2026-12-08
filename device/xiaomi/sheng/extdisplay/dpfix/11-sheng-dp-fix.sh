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
