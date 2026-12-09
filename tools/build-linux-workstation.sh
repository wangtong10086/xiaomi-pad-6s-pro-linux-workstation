#!/usr/bin/env bash
# ==============================================================================
# build-linux-workstation.sh — Build & install all native Linux Workstation
# components for Xiaomi Pad 6S Pro 12.4 (sheng / SM8550-AB).
#
# Components:
#   Debian 13 (arm64) chroot / on-device builds:
#     vaapi_iris3       Qualcomm SM8550 Iris3 VA-API 1.22 driver (msm_drm_drv_video.so)
#     vk_drm_layer      Turnip KGSL DRM implicit layer + UBWC WSI + sync fix
#     kwin_hwc          KWin 6.3 HWC multi-plane direct scanout compositor (kwin_wayland_sheng)
#     sheng_nightlight  KWin Night Light plugin (sheng_nightlight.so)
#     input_mux         8KHz evdev/HID input multiplexer (sheng-input-mux)
#     pipewire_aaudio   PipeWire <-> AAudio shared-memory bridge (sheng-pw-bridge)
#     bwrap             Patched Bubblewrap for chroot pivot_root (sheng-bwrap)
#     configs           Helper wrappers & D-Bus/polkit/GPU env scripts
#
#   Android AOSP host cross-compile (Bionic aarch64):
#     kbd_keepalive     Nanosic 8030 magnetic keyboard MiDevAuth keepalive (sheng-kbd-keepalive)
#
# Usage:
#   ./tools/build-linux-workstation.sh [options]
#
# Options:
#   --chroot <dir>       Run Debian 13 arm64 builds inside chroot <dir>
#                        (omit when already running inside Debian 13 arm64)
#   --kwin-src <dir>     Path to extracted Debian kwin source tree (inside chroot
#                        when --chroot is set; default: /tmp/kwin-src/src_tree)
#   --aosp-root <dir>    AOSP/LineageOS tree root for building kbd_keepalive
#   --build-root <dir>   Intermediate build dir (default: /tmp/sheng-linux-build)
#   --stage-dir <dir>    Also copy built binaries/configs into <dir> (e.g. for
#                        pushing to /data/adb/sheng_boot/bin on the tablet)
#   --only <list>        Comma-separated subset of components:
#                        vaapi_iris3,vk_drm_layer,kwin_hwc,sheng_nightlight,
#                        input_mux,pipewire_aaudio,bwrap,configs,kbd_keepalive
#   --no-install         Build only; skip installing into chroot / system paths
#   --divert-bwrap       When installing bwrap, dpkg-divert /usr/bin/bwrap and
#                        install setuid sheng-bwrap at /usr/bin/bwrap (04755)
#   --dry-run            Print exact build and install commands without running
#   --print-deps         Print Debian 13 (trixie) apt build dependency list & exit
#   -h, --help           Show this help message
# ==============================================================================

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
LINUX_SRC="${REPO_ROOT}/device/xiaomi/sheng/linux_desktop"

CHROOT_DIR=""
KWIN_SRC="/tmp/kwin-src/src_tree"
AOSP_ROOT=""
BUILD_ROOT="/tmp/sheng-linux-build"
STAGE_DIR=""
ONLY_LIST=""
DO_INSTALL=1
DIVERT_BWRAP=0
DRY_RUN=0

usage() {
    sed -n '2,43p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'
}

print_deps() {
    cat << 'EOF'
# Required Debian 13 (trixie, arm64) build dependencies inside the rootfs:
apt-get update && apt-get install -y \
  build-essential cmake ninja-build pkg-config git python3 \
  extra-cmake-modules wayland-protocols libwayland-dev libwayland-bin \
  libdrm-dev libgbm-dev libepoxy-dev libegl-dev libxkbcommon-dev \
  libxcb1-dev libxcb-randr0-dev libxcb-xfixes0-dev libxcb-composite0-dev \
  libfreetype-dev libfontconfig-dev \
  libpipewire-0.3-dev libselinux1-dev libcap-dev libva-dev \
  qt6-base-dev qt6-base-private-dev qt6-declarative-dev \
  libkf6config-dev libkf6coreaddons-dev libkf6crash-dev libkf6globalaccel-dev \
  libkf6i18n-dev libkf6idletime-dev libkf6notifications-dev libkf6service-dev \
  libkf6windowsystem-dev libkglobalacceld-dev kwin-dev

# For kwin_hwc internal headers (KWIN_SRC):
# Ensure 'Types: deb deb-src' is enabled in /etc/apt/sources.list.d/debian.sources, then:
#   mkdir -p /tmp/kwin-src && cd /tmp/kwin-src && apt-get source kwin
#   ln -sfn /tmp/kwin-src/kwin-* /tmp/kwin-src/src_tree
EOF
}

while [ $# -gt 0 ]; do
    case "$1" in
        --chroot)
            CHROOT_DIR="${2:?--chroot requires a directory}"
            shift 2
            ;;
        --kwin-src)
            KWIN_SRC="${2:?--kwin-src requires a directory}"
            shift 2
            ;;
        --aosp-root)
            AOSP_ROOT="${2:?--aosp-root requires a directory}"
            shift 2
            ;;
        --build-root)
            BUILD_ROOT="${2:?--build-root requires a directory}"
            shift 2
            ;;
        --stage-dir)
            STAGE_DIR="${2:?--stage-dir requires a directory}"
            shift 2
            ;;
        --only)
            ONLY_LIST="${2:?--only requires a comma-separated list}"
            shift 2
            ;;
        --no-install)
            DO_INSTALL=0
            shift
            ;;
        --divert-bwrap)
            DIVERT_BWRAP=1
            shift
            ;;
        --dry-run)
            DRY_RUN=1
            shift
            ;;
        --print-deps)
            print_deps
            exit 0
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            echo "[-] Unknown option: $1" >&2
            usage >&2
            exit 2
            ;;
    esac
done

if [ ! -d "${LINUX_SRC}" ]; then
    echo "[-] linux_desktop source directory not found: ${LINUX_SRC}" >&2
    exit 1
fi

ALL_DEB_COMPONENTS=(
    vaapi_iris3
    vk_drm_layer
    kwin_hwc
    sheng_nightlight
    input_mux
    pipewire_aaudio
    bwrap
    configs
)

want_component() {
    local name="$1"
    if [ -z "${ONLY_LIST}" ]; then
        # Default: build all Debian components; also build kbd_keepalive when --aosp-root is given or --dry-run
        if [ "${name}" = "kbd_keepalive" ]; then
            [ -n "${AOSP_ROOT}" ] || [ "${DRY_RUN}" -eq 1 ]
            return $?
        fi
        return 0
    fi
    case ",${ONLY_LIST}," in
        *",${name},"*) return 0 ;;
        *) return 1 ;;
    esac
}

# Validate --only component names
if [ -n "${ONLY_LIST}" ]; then
    IFS=',' read -r -a _req <<< "${ONLY_LIST}"
    for _c in "${_req[@]}"; do
        case "${_c}" in
            vaapi_iris3|vk_drm_layer|kwin_hwc|sheng_nightlight|input_mux|pipewire_aaudio|bwrap|configs|kbd_keepalive)
                ;;
            *)
                echo "[-] Unknown component in --only: ${_c}" >&2
                exit 2
                ;;
        esac
    done
fi

CHROOT_SRC_MOUNT="/tmp/sheng-linux-desktop-src"
CHROOT_STAGE_MOUNT="/tmp/sheng-linux-stage"
MOUNTED_PATHS=()

cleanup_mounts() {
    local idx
    for (( idx=${#MOUNTED_PATHS[@]}-1; idx>=0; idx-- )); do
        umount "${MOUNTED_PATHS[${idx}]}" 2>/dev/null || umount -l "${MOUNTED_PATHS[${idx}]}" 2>/dev/null || true
    done
}
trap cleanup_mounts EXIT

run_in_debian() {
    local script_body="$1"
    if [ -n "${CHROOT_DIR}" ]; then
        if [ "${DRY_RUN}" -eq 1 ]; then
            echo "# [chroot ${CHROOT_DIR}] (source mounted at ${CHROOT_SRC_MOUNT})"
            printf '%s\n' "${script_body}"
            return 0
        fi
        chroot "${CHROOT_DIR}" /usr/bin/env -i \
            PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin \
            HOME=/root \
            TERM="${TERM:-xterm-256color}" \
            /bin/bash -euo pipefail -c "${script_body}"
    else
        if [ "${DRY_RUN}" -eq 1 ]; then
            printf '%s\n' "${script_body}"
            return 0
        fi
        /bin/bash -euo pipefail -c "${script_body}"
    fi
}

setup_chroot_mounts() {
    [ -n "${CHROOT_DIR}" ] || return 0
    [ "${DRY_RUN}" -eq 0 ] || return 0

    if [ "$(id -u)" -ne 0 ]; then
        echo "[-] --chroot requires root privileges (re-run with sudo)." >&2
        exit 1
    fi
    if [ ! -d "${CHROOT_DIR}/usr" ] || [ ! -x "${CHROOT_DIR}/bin/bash" ]; then
        echo "[-] Invalid Debian chroot directory: ${CHROOT_DIR}" >&2
        exit 1
    fi

    # Bind-mount pseudo filesystems only if not already mounted
    local mnt
    for mnt in proc sys dev dev/pts; do
        if ! mountpoint -q "${CHROOT_DIR}/${mnt}" 2>/dev/null; then
            mkdir -p "${CHROOT_DIR}/${mnt}"
            mount --bind "/${mnt}" "${CHROOT_DIR}/${mnt}"
            MOUNTED_PATHS+=("${CHROOT_DIR}/${mnt}")
        fi
    done

    mkdir -p "${CHROOT_DIR}${CHROOT_SRC_MOUNT}"
    mount --bind "${LINUX_SRC}" "${CHROOT_DIR}${CHROOT_SRC_MOUNT}"
    MOUNTED_PATHS+=("${CHROOT_DIR}${CHROOT_SRC_MOUNT}")

    if [ -n "${STAGE_DIR}" ]; then
        mkdir -p "${STAGE_DIR}" "${CHROOT_DIR}${CHROOT_STAGE_MOUNT}"
        mount --bind "${STAGE_DIR}" "${CHROOT_DIR}${CHROOT_STAGE_MOUNT}"
        MOUNTED_PATHS+=("${CHROOT_DIR}${CHROOT_STAGE_MOUNT}")
    fi
}

# Resolve paths seen inside Debian execution context
if [ -n "${CHROOT_DIR}" ]; then
    DEB_SRC="${CHROOT_SRC_MOUNT}"
    DEB_STAGE="${STAGE_DIR:+${CHROOT_STAGE_MOUNT}}"
else
    DEB_SRC="${LINUX_SRC}"
    DEB_STAGE="${STAGE_DIR}"
fi

# Build Debian script for selected components
NEED_DEB=0
for comp in "${ALL_DEB_COMPONENTS[@]}"; do
    if want_component "${comp}"; then
        NEED_DEB=1
        break
    fi
done

if [ "${NEED_DEB}" -eq 1 ]; then
    setup_chroot_mounts
    echo "=== Building Debian 13 arm64 Linux Workstation components ==="

    DEB_CMDS=""
    DEB_CMDS+="JOBS=\"\$(nproc 2>/dev/null || echo 4)\""$'\n'
    DEB_CMDS+="mkdir -p \"${BUILD_ROOT}\""$'\n'
    if [ -n "${DEB_STAGE}" ]; then
        DEB_CMDS+="mkdir -p \"${DEB_STAGE}\""$'\n'
    fi

    if want_component "vaapi_iris3"; then
        # vaapi_iris3/Makefile compiles *.o in-tree; copy to BUILD_ROOT so source tree stays clean.
        DEB_CMDS+=$'\n'"echo '--- [vaapi_iris3] Qualcomm SM8550 Iris3 VA-API 1.22 driver ---'"$'\n'
        DEB_CMDS+="rm -rf \"${BUILD_ROOT}/vaapi_iris3\" && cp -a \"${DEB_SRC}/chrome_gpu/vaapi_iris3\" \"${BUILD_ROOT}/vaapi_iris3\""$'\n'
        DEB_CMDS+="make -C \"${BUILD_ROOT}/vaapi_iris3\" clean && make -C \"${BUILD_ROOT}/vaapi_iris3\" -j\"\${JOBS}\""$'\n'
        if [ "${DO_INSTALL}" -eq 1 ]; then
            DEB_CMDS+="mkdir -p /usr/lib/aarch64-linux-gnu/dri"$'\n'
            DEB_CMDS+="make -C \"${BUILD_ROOT}/vaapi_iris3\" install"$'\n'
        fi
        if [ -n "${DEB_STAGE}" ]; then
            DEB_CMDS+="install -m 0755 \"${BUILD_ROOT}/vaapi_iris3/msm_drm_drv_video.so\" \"${DEB_STAGE}/msm_drm_drv_video.so\""$'\n'
        fi
    fi

    if want_component "vk_drm_layer"; then
        DEB_CMDS+=$'\n'"echo '--- [vk_drm_layer] Turnip KGSL DRM layer, UBWC WSI & DMA_BUF sync fix ---'"$'\n'
        DEB_CMDS+="make -C \"${DEB_SRC}/vk_drm_layer\" BUILD_DIR=\"${BUILD_ROOT}/vk_drm_layer\" clean"$'\n'
        DEB_CMDS+="make -C \"${DEB_SRC}/vk_drm_layer\" BUILD_DIR=\"${BUILD_ROOT}/vk_drm_layer\" -j\"\${JOBS}\""$'\n'
        if [ "${DO_INSTALL}" -eq 1 ]; then
            DEB_CMDS+="make -C \"${DEB_SRC}/vk_drm_layer\" BUILD_DIR=\"${BUILD_ROOT}/vk_drm_layer\" install"$'\n'
        fi
        if [ -n "${DEB_STAGE}" ]; then
            DEB_CMDS+="install -m 0755 \"${BUILD_ROOT}/vk_drm_layer/libVkLayer_sheng_drm.so\" \"${DEB_STAGE}/libVkLayer_sheng_drm.so\""$'\n'
            DEB_CMDS+="install -m 0755 \"${BUILD_ROOT}/vk_drm_layer/libShengDrmSyncFix.so\" \"${DEB_STAGE}/libShengDrmSyncFix.so\""$'\n'
            DEB_CMDS+="install -m 0644 \"${DEB_SRC}/vk_drm_layer/sheng_drm.json\" \"${DEB_STAGE}/sheng_drm.json\""$'\n'
        fi
    fi

    if want_component "kwin_hwc"; then
        DEB_CMDS+=$'\n'"echo '--- [kwin_hwc] KWin 6.3 HWC Multi-Plane Direct Scanout Compositor ---'"$'\n'
        DEB_CMDS+="if [ ! -d \"${KWIN_SRC}/src\" ]; then"$'\n'
        DEB_CMDS+="  echo '[-] KWin source tree missing at ${KWIN_SRC} (pass --kwin-src or run apt-get source kwin)' >&2"$'\n'
        DEB_CMDS+="  exit 1"$'\n'
        DEB_CMDS+="fi"$'\n'
        DEB_CMDS+="cmake -S \"${DEB_SRC}/kwin_hwc\" -B \"${BUILD_ROOT}/kwin_hwc\" \\"$'\n'
        DEB_CMDS+="  -DCMAKE_BUILD_TYPE=Release \\"$'\n'
        DEB_CMDS+="  -DCMAKE_INSTALL_PREFIX=/usr/local \\"$'\n'
        DEB_CMDS+="  -DKWIN_SRC=\"${KWIN_SRC}\""$'\n'
        DEB_CMDS+="cmake --build \"${BUILD_ROOT}/kwin_hwc\" -j\"\${JOBS}\""$'\n'
        if [ "${DO_INSTALL}" -eq 1 ]; then
            DEB_CMDS+="cmake --install \"${BUILD_ROOT}/kwin_hwc\""$'\n'
        fi
        if [ -n "${DEB_STAGE}" ]; then
            DEB_CMDS+="install -m 0755 \"${BUILD_ROOT}/kwin_hwc/kwin_wayland_sheng\" \"${DEB_STAGE}/kwin_wayland_sheng\""$'\n'
        fi
    fi

    if want_component "sheng_nightlight"; then
        DEB_CMDS+=$'\n'"echo '--- [sheng_nightlight] KWin Night Light Plugin ---'"$'\n'
        DEB_CMDS+="cmake -S \"${DEB_SRC}/sheng_nightlight\" -B \"${BUILD_ROOT}/sheng_nightlight\" \\"$'\n'
        DEB_CMDS+="  -DCMAKE_BUILD_TYPE=Release \\"$'\n'
        DEB_CMDS+="  -DCMAKE_INSTALL_PREFIX=/usr \\"$'\n'
        DEB_CMDS+="  -DKDE_INSTALL_PLUGINDIR=/usr/lib/aarch64-linux-gnu/qt6/plugins"$'\n'
        DEB_CMDS+="cmake --build \"${BUILD_ROOT}/sheng_nightlight\" -j\"\${JOBS}\""$'\n'
        if [ "${DO_INSTALL}" -eq 1 ]; then
            DEB_CMDS+="cmake --install \"${BUILD_ROOT}/sheng_nightlight\""$'\n'
            DEB_CMDS+="NIGHTLIGHT_SO=\"\$(find \"${BUILD_ROOT}/sheng_nightlight\" -name 'sheng_nightlight.so' -print -quit)\""$'\n'
            DEB_CMDS+="if [ -n \"\${NIGHTLIGHT_SO}\" ] && [ ! -f /usr/lib/aarch64-linux-gnu/qt6/plugins/kwin/effects/plugins/sheng_nightlight.so ]; then"$'\n'
            DEB_CMDS+="  install -D -m 0755 \"\${NIGHTLIGHT_SO}\" /usr/lib/aarch64-linux-gnu/qt6/plugins/kwin/effects/plugins/sheng_nightlight.so"$'\n'
            DEB_CMDS+="fi"$'\n'
        fi
        if [ -n "${DEB_STAGE}" ]; then
            DEB_CMDS+="NIGHTLIGHT_SO=\"\$(find \"${BUILD_ROOT}/sheng_nightlight\" -name 'sheng_nightlight.so' -print -quit)\""$'\n'
            DEB_CMDS+="[ -n \"\${NIGHTLIGHT_SO}\" ] && install -m 0755 \"\${NIGHTLIGHT_SO}\" \"${DEB_STAGE}/sheng_nightlight.so\""$'\n'
        fi
    fi

    if want_component "input_mux"; then
        DEB_CMDS+=$'\n'"echo '--- [input_mux] Unified 8KHz evdev/HID Input Multiplexer ---'"$'\n'
        DEB_CMDS+="make -C \"${DEB_SRC}/input_mux\" BUILD_DIR=\"${BUILD_ROOT}/input_mux\" clean"$'\n'
        DEB_CMDS+="make -C \"${DEB_SRC}/input_mux\" BUILD_DIR=\"${BUILD_ROOT}/input_mux\" -j\"\${JOBS}\""$'\n'
        if [ "${DO_INSTALL}" -eq 1 ]; then
            DEB_CMDS+="make -C \"${DEB_SRC}/input_mux\" BUILD_DIR=\"${BUILD_ROOT}/input_mux\" install"$'\n'
        fi
        if [ -n "${DEB_STAGE}" ]; then
            DEB_CMDS+="install -m 0755 \"${BUILD_ROOT}/input_mux/sheng-input-mux\" \"${DEB_STAGE}/sheng-input-mux\""$'\n'
        fi
    fi

    if want_component "pipewire_aaudio"; then
        DEB_CMDS+=$'\n'"echo '--- [pipewire_aaudio] PipeWire <-> AAudio Shared-Memory Bridge ---'"$'\n'
        DEB_CMDS+="make -C \"${DEB_SRC}/pipewire_aaudio\" BUILD_DIR=\"${BUILD_ROOT}/pipewire_aaudio\" clean"$'\n'
        DEB_CMDS+="make -C \"${DEB_SRC}/pipewire_aaudio\" BUILD_DIR=\"${BUILD_ROOT}/pipewire_aaudio\" -j\"\${JOBS}\""$'\n'
        if [ "${DO_INSTALL}" -eq 1 ]; then
            DEB_CMDS+="make -C \"${DEB_SRC}/pipewire_aaudio\" BUILD_DIR=\"${BUILD_ROOT}/pipewire_aaudio\" install"$'\n'
        fi
        if [ -n "${DEB_STAGE}" ]; then
            DEB_CMDS+="install -m 0755 \"${BUILD_ROOT}/pipewire_aaudio/sheng-pw-bridge\" \"${DEB_STAGE}/sheng-pw-bridge\""$'\n'
        fi
    fi

    if want_component "bwrap"; then
        DEB_CMDS+=$'\n'"echo '--- [bwrap] Bubblewrap Chroot Pivot-Root Fix (sheng-bwrap) ---'"$'\n'
        DEB_CMDS+="make -C \"${DEB_SRC}/bwrap\" BUILD_DIR=\"${BUILD_ROOT}/bwrap\" clean"$'\n'
        DEB_CMDS+="make -C \"${DEB_SRC}/bwrap\" BUILD_DIR=\"${BUILD_ROOT}/bwrap\" -j\"\${JOBS}\""$'\n'
        if [ "${DO_INSTALL}" -eq 1 ]; then
            DEB_CMDS+="install -D -m 04755 \"${BUILD_ROOT}/bwrap/sheng-bwrap\" /usr/local/bin/sheng-bwrap"$'\n'
            if [ "${DIVERT_BWRAP}" -eq 1 ]; then
                DEB_CMDS+="if [ ! -f /usr/bin/bwrap.distrib ] && command -v dpkg-divert >/dev/null 2>&1; then"$'\n'
                DEB_CMDS+="  dpkg-divert --local --rename --divert /usr/bin/bwrap.distrib --add /usr/bin/bwrap"$'\n'
                DEB_CMDS+="fi"$'\n'
                DEB_CMDS+="install -D -m 04755 \"${BUILD_ROOT}/bwrap/sheng-bwrap\" /usr/bin/bwrap"$'\n'
            fi
        fi
        if [ -n "${DEB_STAGE}" ]; then
            DEB_CMDS+="install -m 0755 \"${BUILD_ROOT}/bwrap/sheng-bwrap\" \"${DEB_STAGE}/sheng-bwrap\""$'\n'
        fi
    fi

    if want_component "configs"; then
        DEB_CMDS+=$'\n'"echo '--- [configs] GPU Env, Chrome Wrapper, D-Bus/Polkit Bridges & Scaling ---'"$'\n'
        if [ "${DO_INSTALL}" -eq 1 ]; then
            DEB_CMDS+="install -D -m 0644 \"${DEB_SRC}/chrome_gpu/gpu_env.sh\" /usr/local/share/sheng/gpu_env.sh"$'\n'
            DEB_CMDS+="install -D -m 0755 \"${DEB_SRC}/chrome_gpu/sheng-google-chrome\" /usr/local/bin/google-chrome-stable"$'\n'
            DEB_CMDS+="install -D -m 0755 \"${DEB_SRC}/chrome_gpu/sheng-google-chrome\" /usr/local/bin/google-chrome"$'\n'
            DEB_CMDS+="install -D -m 0644 \"${DEB_SRC}/chrome_gpu/google-chrome.desktop\" /usr/local/share/applications/google-chrome.desktop"$'\n'
            DEB_CMDS+="install -D -m 0755 \"${DEB_SRC}/dbus_bridges/sheng_dbus_bridge.py\" /usr/local/bin/sheng-dbus-bridge"$'\n'
            DEB_CMDS+="install -D -m 0644 \"${DEB_SRC}/dbus_bridges/sheng-bridges.conf\" /etc/dbus-1/system.d/sheng-bridges.conf"$'\n'
            DEB_CMDS+="install -D -m 0644 \"${DEB_SRC}/dbus_bridges/50-sheng-droid.rules\" /etc/polkit-1/rules.d/50-sheng-droid.rules"$'\n'
            DEB_CMDS+="install -D -m 0644 \"${DEB_SRC}/scaling/kitty_zoom_persist.py\" /usr/local/share/sheng/kitty_zoom_persist.py"$'\n'
            DEB_CMDS+="install -D -m 0755 \"${DEB_SRC}/bwrap/sheng-codex\" /usr/local/bin/codex"$'\n'
            DEB_CMDS+="install -D -m 0644 \"${DEB_SRC}/bwrap/sheng-codex-env.sh\" /etc/profile.d/sheng-codex-env.sh"$'\n'
        fi
        if [ -n "${DEB_STAGE}" ]; then
            DEB_CMDS+="install -m 0644 \"${DEB_SRC}/chrome_gpu/gpu_env.sh\" \"${DEB_STAGE}/gpu_env.sh\""$'\n'
            DEB_CMDS+="install -m 0755 \"${DEB_SRC}/chrome_gpu/sheng-google-chrome\" \"${DEB_STAGE}/sheng-google-chrome\""$'\n'
            DEB_CMDS+="install -m 0644 \"${DEB_SRC}/chrome_gpu/google-chrome.desktop\" \"${DEB_STAGE}/google-chrome.desktop\""$'\n'
            DEB_CMDS+="install -m 0755 \"${DEB_SRC}/dbus_bridges/sheng_dbus_bridge.py\" \"${DEB_STAGE}/sheng-dbus-bridge.py\""$'\n'
            DEB_CMDS+="install -m 0644 \"${DEB_SRC}/dbus_bridges/sheng-bridges.conf\" \"${DEB_STAGE}/sheng-bridges.conf\""$'\n'
            DEB_CMDS+="install -m 0644 \"${DEB_SRC}/dbus_bridges/50-sheng-droid.rules\" \"${DEB_STAGE}/50-sheng-droid.rules\""$'\n'
            DEB_CMDS+="install -m 0644 \"${DEB_SRC}/scaling/kitty_zoom_persist.py\" \"${DEB_STAGE}/kitty_zoom_persist.py\""$'\n'
            DEB_CMDS+="install -m 0755 \"${DEB_SRC}/bwrap/sheng-codex\" \"${DEB_STAGE}/sheng-codex\""$'\n'
            DEB_CMDS+="install -m 0644 \"${DEB_SRC}/bwrap/sheng-codex-env.sh\" \"${DEB_STAGE}/sheng-codex-env.sh\""$'\n'
        fi
    fi

    run_in_debian "${DEB_CMDS}"
fi

# Android Bionic host-side cross-compile: kbd_keepalive (Nanosic 8030 MiDevAuth daemon)
if want_component "kbd_keepalive"; then
    echo ""
    echo "=== Building Android Bionic host component: kbd_keepalive ==="
    if [ "${DRY_RUN}" -eq 1 ]; then
        _aosp_show="${AOSP_ROOT:-<AOSP_ROOT>}"
        cat << EOF
# [Android host cross-compile — requires built AOSP out/soong + out/target/product/sheng/system/lib64]
make -C "${LINUX_SRC}/kbd_keepalive" \\
  AOSP_ROOT="${_aosp_show}" \\
  BUILD_DIR="${BUILD_ROOT}/kbd_keepalive" clean all
# Deploy binary to device: /data/adb/sheng_boot/bin/sheng-kbd-keepalive (chmod 0755)
EOF
        if [ -n "${STAGE_DIR}" ]; then
            echo "install -D -m 0755 \"${BUILD_ROOT}/kbd_keepalive/sheng-kbd-keepalive\" \"${STAGE_DIR}/sheng-kbd-keepalive\""
        fi
    else
        if [ -z "${AOSP_ROOT}" ] || [ ! -d "${AOSP_ROOT}" ]; then
            echo "[-] Building kbd_keepalive requires --aosp-root <AOSP_ROOT> (with compiled Bionic/HIDL libs)." >&2
            exit 1
        fi
        AOSP_ABS="$(cd "${AOSP_ROOT}" && pwd)"
        CLANG_ARGS=()
        if [ ! -d "${AOSP_ABS}/prebuilts/clang/host/linux-x86/clang-r574158" ]; then
            latest_clang="$(find "${AOSP_ABS}/prebuilts/clang/host/linux-x86" -maxdepth 1 -type d -name 'clang-r*' | sort -V | tail -n 1 || true)"
            if [ -n "${latest_clang}" ]; then
                CLANG_ARGS+=(CLANG_DIR="${latest_clang}")
            fi
        fi
        make -C "${LINUX_SRC}/kbd_keepalive" \
            AOSP_ROOT="${AOSP_ABS}" \
            "${CLANG_ARGS[@]}" \
            BUILD_DIR="${BUILD_ROOT}/kbd_keepalive" \
            clean all
        echo "  [ok] Built ${BUILD_ROOT}/kbd_keepalive/sheng-kbd-keepalive"
        if [ -n "${STAGE_DIR}" ]; then
            mkdir -p "${STAGE_DIR}"
            install -m 0755 "${BUILD_ROOT}/kbd_keepalive/sheng-kbd-keepalive" "${STAGE_DIR}/sheng-kbd-keepalive"
            echo "  [ok] Staged to ${STAGE_DIR}/sheng-kbd-keepalive"
        fi
    fi
fi

echo ""
echo "[+] build-linux-workstation.sh completed."
