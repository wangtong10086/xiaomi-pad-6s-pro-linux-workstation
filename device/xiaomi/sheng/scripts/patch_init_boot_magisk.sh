#!/usr/bin/env bash
# ==============================================================================
# Host-side Magisk v31.1 init_boot.img Patching Script for Xiaomi Pad 6S Pro (sheng)
# Authoritative Source: ORIGINAL_REQUEST.md §R2, PROJECT.md FEAT-07
# Uses libmagiskboot.so (x86_64) + boot_patch.sh with PREINITDEVICE=metadata.
# ==============================================================================

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
DEVICE_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"

# Target init_boot image
INIT_BOOT_IMG="${1:-${OUT:-}/init_boot.img}"
OUTPUT_IMG="${2:-${INIT_BOOT_IMG}}"
MAGISK_APK="${3:-${DEVICE_DIR}/preseed/staged/Magisk.apk}"

if [ -z "${INIT_BOOT_IMG}" ] || [ ! -f "${INIT_BOOT_IMG}" ]; then
    echo "[-] Error: init_boot.img not found at '${INIT_BOOT_IMG}'" >&2
    echo "    Usage: $0 <path_to_init_boot.img> [output_path] [path_to_Magisk.apk]" >&2
    exit 1
fi

if [ ! -f "${MAGISK_APK}" ]; then
    echo "[-] Error: Magisk APK not found at '${MAGISK_APK}'" >&2
    exit 1
fi

echo "[+] Starting Magisk v31.1 init_boot ramdisk patch..."
echo "    Target image : ${INIT_BOOT_IMG}"
echo "    Output image : ${OUTPUT_IMG}"
echo "    Magisk APK   : ${MAGISK_APK}"

WORK_DIR="$(mktemp -d /tmp/magisk_patch_sheng_XXXXXX)"
cleanup() {
    rm -rf "${WORK_DIR}"
}
trap cleanup EXIT

# Extract host x86_64 tools and target arm64 payloads
unzip -p "${MAGISK_APK}" lib/x86_64/libmagiskboot.so > "${WORK_DIR}/magiskboot"
chmod +x "${WORK_DIR}/magiskboot"

unzip -p "${MAGISK_APK}" lib/arm64-v8a/libmagiskinit.so > "${WORK_DIR}/magiskinit"
unzip -p "${MAGISK_APK}" lib/arm64-v8a/libmagisk.so > "${WORK_DIR}/magisk"
unzip -p "${MAGISK_APK}" lib/arm64-v8a/libinit-ld.so > "${WORK_DIR}/init-ld"
unzip -p "${MAGISK_APK}" lib/arm64-v8a/libmagiskpolicy.so > "${WORK_DIR}/magiskpolicy"
unzip -p "${MAGISK_APK}" lib/arm64-v8a/libbusybox.so > "${WORK_DIR}/busybox"
unzip -p "${MAGISK_APK}" lib/arm64-v8a/libbootctl.so > "${WORK_DIR}/bootctl"
unzip -p "${MAGISK_APK}" lib/armeabi-v7a/libmagisk.so > "${WORK_DIR}/magisk32"
unzip -p "${MAGISK_APK}" assets/boot_patch.sh > "${WORK_DIR}/boot_patch.sh"
unzip -p "${MAGISK_APK}" assets/util_functions.sh > "${WORK_DIR}/util_functions.sh"
chmod +x "${WORK_DIR}/boot_patch.sh"

# Ensure dos2unix availability to avoid harmless stderr warnings
if ! command -v dos2unix >/dev/null 2>&1; then
    mkdir -p "${WORK_DIR}/bin"
    cat << 'EOF' > "${WORK_DIR}/bin/dos2unix"
#!/bin/sh
exit 0
EOF
    chmod +x "${WORK_DIR}/bin/dos2unix"
    export PATH="${WORK_DIR}/bin:${PATH}"
fi

# Export required environment variables for Android 16 Boot v4 / GKI metadata layout
export BOOTMODE=true
export KEEPVERITY=true
export KEEPFORCEENCRYPT=true
export PREINITDEVICE=metadata

# Copy target image into working directory
cp "${INIT_BOOT_IMG}" "${WORK_DIR}/input.img"

# Run boot patcher
(
    cd "${WORK_DIR}"
    bash boot_patch.sh input.img
)

if [ ! -f "${WORK_DIR}/new-boot.img" ]; then
    echo "[-] Error: boot_patch.sh did not produce new-boot.img" >&2
    exit 1
fi

NEW_SIZE=$(stat -c%s "${WORK_DIR}/new-boot.img")
if [ "${NEW_SIZE}" -le 0 ]; then
    echo "[-] Error: Generated image is empty" >&2
    exit 1
fi

# Ensure parent directory for destination exists
mkdir -p "$(dirname "${OUTPUT_IMG}")"
cp "${WORK_DIR}/new-boot.img" "${OUTPUT_IMG}"

NEW_SHA256=$(sha256sum "${OUTPUT_IMG}" | awk '{print $1}')
echo "[+] Successfully patched init_boot with Magisk v31.1!"
echo "    Destination : ${OUTPUT_IMG}"
echo "    Size        : ${NEW_SIZE} bytes"
echo "    SHA-256     : ${NEW_SHA256}"

exit 0
