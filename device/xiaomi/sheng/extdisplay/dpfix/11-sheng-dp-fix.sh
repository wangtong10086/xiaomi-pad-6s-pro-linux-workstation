#!/system/bin/sh
# Xiaomi Pad 6S Pro 12.4 (sheng) external USB-C/DP HDMI stability profile.
# - Disables DP DSC/FEC (prevents ~200ms Xiaomi 2717:50bb dock resets).
# - Caps widebus max_pclk_khz=270000 (= 540 MHz uncompressed 24bpp 2-lane HBR3 ceiling:
#   keeps 2560x1440@120Hz 24bpp 497.75 MHz, filters >540 MHz modes like 144Hz/4K60 that
#   degrade to broken 18bpp).
# - Keeps max_bw_code=30 (note: Qualcomm dp_panel_read_sink_caps rejects DPCD as invalid
#   and falls back to RBR 1-lane if max_bw_code < sink DPCD rate) and link_bw_code=0 (auto).
# - Raises connect_notification_delay_ms from 150ms to 500ms so USB-C PD/UCSI + PS5169 +
#   dock bridge settle before HPD connect notification.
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
        [ -w "$DBG_MNT/drm_dp/max_pclk_khz" ] && echo 270000 > "$DBG_MNT/drm_dp/max_pclk_khz" 2>/dev/null || true
        [ -w "$DBG_MNT/drm_dp/max_lclk_khz" ] && echo 810000 > "$DBG_MNT/drm_dp/max_lclk_khz" 2>/dev/null || true
        [ -w "$DBG_MNT/drm_dp/max_bw_code" ] && echo 30 > "$DBG_MNT/drm_dp/max_bw_code" 2>/dev/null || true
        [ -w "$DBG_MNT/drm_dp/link_bw_code" ] && echo 0 > "$DBG_MNT/drm_dp/link_bw_code" 2>/dev/null || true
        [ -w "$DBG_MNT/drm_dp/connect_notification_delay_ms" ] && echo 500 > "$DBG_MNT/drm_dp/connect_notification_delay_ms" 2>/dev/null || true
        umount "$DBG_MNT" 2>/dev/null || true
    fi
    rmdir "$DBG_MNT" 2>/dev/null || true
fi

# Prefer native 2560x1440@120 (24bpp uncompressed) when advertised; HWTVDRM::GetConfigIndex safely
# leaves index=0 (EDID preferred mode) when a monitor does not advertise 2560x1440@120.
if [ -z "$(getprop vendor.display.hdmi_cfg_idx 2>/dev/null)" ]; then
    setprop vendor.display.hdmi_cfg_idx 2560:1440:120:rgb 2>/dev/null || true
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
