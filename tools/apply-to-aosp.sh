#!/usr/bin/env bash
# ==============================================================================
# apply-to-aosp.sh — Apply Xiaomi Pad 6S Pro (sheng) device tree & patch series
# onto a fresh LineageOS 23.2 (Android 16) AOSP checkout.
#
# Usage:
#   ./tools/apply-to-aosp.sh [options] <AOSP_ROOT>
#
# Options:
#   --dry-run, --check   Verify device tree sync & cumulative patch clean-apply
#                        without modifying <AOSP_ROOT>
#   --skip-vendor        Skip patches for vendor/xiaomi/sheng
#   --skip-kernel        Skip patches for device/xiaomi/sheng-kernel
#   --skip-device-tree   Do not copy device/xiaomi/sheng into <AOSP_ROOT>
#   --no-3way            Pass --no-3way to git am (strict context match)
#   -h, --help           Show this help message
# ==============================================================================

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
PATCHES_DIR="${REPO_ROOT}/patches"
DEVICE_SRC="${REPO_ROOT}/device/xiaomi/sheng"

DRY_RUN=0
SKIP_VENDOR=0
SKIP_KERNEL=0
SKIP_DEVICE_TREE=0
USE_3WAY=1
AOSP_ROOT=""

usage() {
    sed -n '2,18p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'
}

while [ $# -gt 0 ]; do
    case "$1" in
        --dry-run|--check)
            DRY_RUN=1
            shift
            ;;
        --skip-vendor)
            SKIP_VENDOR=1
            shift
            ;;
        --skip-kernel)
            SKIP_KERNEL=1
            shift
            ;;
        --skip-device-tree)
            SKIP_DEVICE_TREE=1
            shift
            ;;
        --no-3way)
            USE_3WAY=0
            shift
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        -*)
            echo "[-] Unknown option: $1" >&2
            usage >&2
            exit 2
            ;;
        *)
            if [ -n "${AOSP_ROOT}" ]; then
                echo "[-] Unexpected extra argument: $1" >&2
                usage >&2
                exit 2
            fi
            AOSP_ROOT="$1"
            shift
            ;;
    esac
done

if [ -z "${AOSP_ROOT}" ]; then
    echo "[-] Missing required <AOSP_ROOT> argument." >&2
    usage >&2
    exit 2
fi

if [ ! -d "${AOSP_ROOT}" ]; then
    echo "[-] AOSP root directory does not exist: ${AOSP_ROOT}" >&2
    exit 1
fi
AOSP_ROOT="$(cd "${AOSP_ROOT}" && pwd)"

if [ ! -d "${PATCHES_DIR}" ] || [ ! -d "${DEVICE_SRC}" ]; then
    echo "[-] Repository layout incomplete under ${REPO_ROOT}" >&2
    exit 1
fi

# Explicit mapping for all 14 patch directories -> exact AOSP relative paths.
# Order: build/core/sepolicy/common -> frameworks/apps -> kernel/vendor.
PATCH_DIRS=(
    "build_soong"
    "device_qcom_sepolicy"
    "device_qcom_sepolicy_vndr_sm8550"
    "device_xiaomi_sheng-kernel"
    "device_xiaomi_sm8550-common"
    "external_mesa3d"
    "external_rust_android-crates-io"
    "frameworks_base"
    "packages_apps_Launcher3"
    "packages_modules_Virtualization"
    "system_core"
    "system_sepolicy"
    "vendor_lineage"
    "vendor_xiaomi_sheng"
)

declare -A PATCH_TO_REPO=(
    ["build_soong"]="build/soong"
    ["device_qcom_sepolicy"]="device/qcom/sepolicy"
    ["device_qcom_sepolicy_vndr_sm8550"]="device/qcom/sepolicy_vndr/sm8550"
    ["device_xiaomi_sheng-kernel"]="device/xiaomi/sheng-kernel"
    ["device_xiaomi_sm8550-common"]="device/xiaomi/sm8550-common"
    ["external_mesa3d"]="external/mesa3d"
    ["external_rust_android-crates-io"]="external/rust/android-crates-io"
    ["frameworks_base"]="frameworks/base"
    ["packages_apps_Launcher3"]="packages/apps/Launcher3"
    ["packages_modules_Virtualization"]="packages/modules/Virtualization"
    ["system_core"]="system/core"
    ["system_sepolicy"]="system/sepolicy"
    ["vendor_lineage"]="vendor/lineage"
    ["vendor_xiaomi_sheng"]="vendor/xiaomi/sheng"
)

# Guard against unmapped patch directories added in future updates.
for d in "${PATCHES_DIR}"/*; do
    [ -d "${d}" ] || continue
    b="$(basename "${d}")"
    if [ -z "${PATCH_TO_REPO[${b}]+x}" ]; then
        echo "[-] Unmapped patch directory in patches/: ${b}" >&2
        echo "    Update PATCH_DIRS and PATCH_TO_REPO in tools/apply-to-aosp.sh." >&2
        exit 1
    fi
done

# Ensure a fallback committer identity for git am if the user has not configured one.
ensure_git_identity() {
    local repo_dir="$1"
    if [ -z "$(git -C "${repo_dir}" config user.name 2>/dev/null || true)" ]; then
        export GIT_COMMITTER_NAME="${GIT_COMMITTER_NAME:-Sheng Builder}"
    fi
    if [ -z "$(git -C "${repo_dir}" config user.email 2>/dev/null || true)" ]; then
        export GIT_COMMITTER_EMAIL="${GIT_COMMITTER_EMAIL:-builder@localhost}"
    fi
}

# Extract unfolded Subject and Change-Id using git mailinfo (matches git am exactly).
parse_patch_meta() {
    local patch_file="$1"
    local tmp_msg="$2"
    local info
    info="$(git mailinfo "${tmp_msg}" /dev/null < "${patch_file}" 2>/dev/null || true)"
    PATCH_SUBJECT="$(printf '%s\n' "${info}" | sed -n 's/^Subject: //p' | head -n 1)"
    PATCH_CHANGE_ID="$(awk '/^Change-Id:[[:space:]]+/ { print $2; exit }' "${tmp_msg}" 2>/dev/null || true)"
}

# Check if a patch is already present in recent git history (by Change-Id or exact Subject).
is_patch_applied() {
    local repo_dir="$1"
    local change_id="$2"
    local subject="$3"

    if [ -n "${change_id}" ]; then
        if [ -n "$(git -C "${repo_dir}" log -n 300 --fixed-strings --grep="Change-Id: ${change_id}" --format='%H' 2>/dev/null | head -n 1)" ]; then
            return 0
        fi
    fi

    if [ -n "${subject}" ]; then
        if git -C "${repo_dir}" log -n 300 --format='%s' 2>/dev/null | grep -Fxq -- "${subject}"; then
            return 0
        fi
    fi

    return 1
}

sync_device_tree() {
    local dst="${AOSP_ROOT}/device/xiaomi/sheng"
    echo "=== [1/2] Syncing device/xiaomi/sheng -> ${dst} ==="

    if [ "${SKIP_DEVICE_TREE}" -eq 1 ]; then
        echo "  [skip] --skip-device-tree requested"
        return 0
    fi

    if [ "${DRY_RUN}" -eq 1 ]; then
        echo "  [dry-run] Would sync ${DEVICE_SRC}/ -> ${dst}/"
        echo "  [dry-run] Would preserve any user-staged files under ${dst}/preseed/staged/"
        return 0
    fi

    mkdir -p "${dst}" "${dst}/preseed/staged"

    if command -v rsync >/dev/null 2>&1; then
        # Pass 1: mirror device tree excluding .git and preseed/staged
        rsync -a --delete \
            --exclude='.git' \
            --exclude='/preseed/staged/' \
            "${DEVICE_SRC}/" "${dst}/"
        # Pass 2: overlay open-source preseed templates WITHOUT deleting user-placed files
        if [ -d "${DEVICE_SRC}/preseed/staged" ]; then
            rsync -a "${DEVICE_SRC}/preseed/staged/" "${dst}/preseed/staged/"
        fi
    else
        # Portable fallback without rsync: preserve existing preseed/staged
        local stage_bak=""
        if [ -d "${dst}/preseed/staged" ]; then
            stage_bak="$(mktemp -d)"
            cp -a "${dst}/preseed/staged/." "${stage_bak}/"
        fi
        cp -a "${DEVICE_SRC}/." "${dst}/"
        if [ -n "${stage_bak}" ]; then
            mkdir -p "${dst}/preseed/staged"
            cp -a "${stage_bak}/." "${dst}/preseed/staged/"
            rm -rf "${stage_bak}"
        fi
    fi

    echo "  [ok] Synced device/xiaomi/sheng (preserved preseed/staged/)"
}

apply_repo_patches() {
    local pkey="$1"
    local rel_repo="${PATCH_TO_REPO[${pkey}]}"
    local repo_dir="${AOSP_ROOT}/${rel_repo}"
    local pdir="${PATCHES_DIR}/${pkey}"

    if [ "${SKIP_VENDOR}" -eq 1 ] && [ "${pkey}" = "vendor_xiaomi_sheng" ]; then
        echo "  [skip] ${rel_repo} (--skip-vendor)"
        SKIPPED_REPOS=$((SKIPPED_REPOS + 1))
        return 0
    fi
    if [ "${SKIP_KERNEL}" -eq 1 ] && [ "${pkey}" = "device_xiaomi_sheng-kernel" ]; then
        echo "  [skip] ${rel_repo} (--skip-kernel)"
        SKIPPED_REPOS=$((SKIPPED_REPOS + 1))
        return 0
    fi

    if [ ! -d "${repo_dir}" ] || ! git -C "${repo_dir}" rev-parse --git-dir >/dev/null 2>&1; then
        echo "  [FAIL] Missing git repository: ${repo_dir}" >&2
        echo "         Did you copy manifests/sheng.xml to .repo/local_manifests/ and run 'repo sync'?" >&2
        FAILED_REPOS=$((FAILED_REPOS + 1))
        return 1
    fi

    # Check for unfinished git am session
    local git_dir
    git_dir="$(git -C "${repo_dir}" rev-parse --git-dir)"
    case "${git_dir}" in
        /*) ;;
        *) git_dir="${repo_dir}/${git_dir}" ;;
    esac
    if [ -d "${git_dir}/rebase-apply" ]; then
        echo "  [FAIL] ${rel_repo} has an in-progress 'git am' session (${git_dir}/rebase-apply)." >&2
        echo "         Resolve or run: git -C \"${repo_dir}\" am --abort" >&2
        FAILED_REPOS=$((FAILED_REPOS + 1))
        return 1
    fi

    if [ "${DRY_RUN}" -eq 0 ] && [ -n "$(git -C "${repo_dir}" status --porcelain 2>/dev/null)" ]; then
        echo "  [FAIL] ${rel_repo} has uncommitted local modifications; clean or stash first." >&2
        FAILED_REPOS=$((FAILED_REPOS + 1))
        return 1
    fi

    local patches=()
    local f
    for f in "${pdir}"/*.patch; do
        [ -f "${f}" ] && patches+=("${f}")
    done

    if [ "${#patches[@]}" -eq 0 ]; then
        echo "  [ok]   ${rel_repo}: 0 patches"
        return 0
    fi

    local pending=()
    local already=0
    local tmp_msg
    tmp_msg="$(mktemp)"

    for f in "${patches[@]}"; do
        PATCH_SUBJECT=""
        PATCH_CHANGE_ID=""
        parse_patch_meta "${f}" "${tmp_msg}"
        if is_patch_applied "${repo_dir}" "${PATCH_CHANGE_ID}" "${PATCH_SUBJECT}"; then
            already=$((already + 1))
        else
            pending+=("${f}")
        fi
    done
    rm -f "${tmp_msg}"

    if [ "${#pending[@]}" -eq 0 ]; then
        echo "  [ok]   ${rel_repo}: all ${already}/${#patches[@]} patches already applied"
        ALREADY_PATCHES=$((ALREADY_PATCHES + already))
        return 0
    fi

    ALREADY_PATCHES=$((ALREADY_PATCHES + already))

    if [ "${DRY_RUN}" -eq 1 ]; then
        # Perform cumulative zero-mutation check using an isolated temp index & object dir.
        local tmp_git idx_src obj_src
        tmp_git="$(mktemp -d)"
        mkdir -p "${tmp_git}/objects"
        idx_src="$(git -C "${repo_dir}" rev-parse --git-path index)"
        obj_src="$(git -C "${repo_dir}" rev-parse --git-path objects)"
        case "${idx_src}" in /*) ;; *) idx_src="${repo_dir}/${idx_src}" ;; esac
        case "${obj_src}" in /*) ;; *) obj_src="${repo_dir}/${obj_src}" ;; esac

        cp "${idx_src}" "${tmp_git}/index"
        local apply_ok=1
        for f in "${pending[@]}"; do
            if ! GIT_INDEX_FILE="${tmp_git}/index" \
                 GIT_OBJECT_DIRECTORY="${tmp_git}/objects" \
                 GIT_ALTERNATE_OBJECT_DIRECTORIES="${obj_src}" \
                 git -C "${repo_dir}" apply --cached "${f}" >/dev/null 2>&1; then
                echo "  [FAIL] ${rel_repo}: dry-run failed on $(basename "${f}")" >&2
                GIT_INDEX_FILE="${tmp_git}/index" \
                GIT_OBJECT_DIRECTORY="${tmp_git}/objects" \
                GIT_ALTERNATE_OBJECT_DIRECTORIES="${obj_src}" \
                git -C "${repo_dir}" apply --cached --check "${f}" 2>&1 | sed 's/^/         /' >&2 || true
                apply_ok=0
                break
            fi
        done
        rm -rf "${tmp_git}"

        if [ "${apply_ok}" -eq 1 ]; then
            echo "  [check] ${rel_repo}: ${#pending[@]} pending clean-apply (${already} already applied)"
            APPLIED_PATCHES=$((APPLIED_PATCHES + ${#pending[@]}))
            return 0
        else
            FAILED_REPOS=$((FAILED_REPOS + 1))
            return 1
        fi
    fi

    ensure_git_identity "${repo_dir}"
    local am_args=()
    if [ "${USE_3WAY}" -eq 1 ]; then
        am_args+=(--3way)
    fi

    for f in "${pending[@]}"; do
        if ! git -C "${repo_dir}" am "${am_args[@]}" "${f}" >/dev/null 2>&1; then
            echo "  [FAIL] ${rel_repo}: git am failed on $(basename "${f}")" >&2
            echo "         Inspect conflicts in ${repo_dir} or abort with:" >&2
            echo "           git -C \"${repo_dir}\" am --abort" >&2
            FAILED_REPOS=$((FAILED_REPOS + 1))
            return 1
        fi
        APPLIED_PATCHES=$((APPLIED_PATCHES + 1))
    done

    echo "  [ok]   ${rel_repo}: applied ${#pending[@]} patches (${already} already applied)"
    return 0
}

echo "Xiaomi Pad 6S Pro (sheng) -> LineageOS 23.2 integration"
echo "  Source repo : ${REPO_ROOT}"
echo "  AOSP root   : ${AOSP_ROOT}"
echo "  Mode        : $([ "${DRY_RUN}" -eq 1 ] && echo "DRY-RUN / CHECK" || echo "APPLY")"
echo ""

sync_device_tree
echo ""
echo "=== [2/2] Applying patch series (${#PATCH_DIRS[@]} repositories) ==="

APPLIED_PATCHES=0
ALREADY_PATCHES=0
SKIPPED_REPOS=0
FAILED_REPOS=0

for pkey in "${PATCH_DIRS[@]}"; do
    apply_repo_patches "${pkey}" || true
done

echo ""
echo "========================================"
if [ "${DRY_RUN}" -eq 1 ]; then
    echo "DRY-RUN SUMMARY: clean_pending=${APPLIED_PATCHES} already_applied=${ALREADY_PATCHES} skipped_repos=${SKIPPED_REPOS} failed_repos=${FAILED_REPOS}"
else
    echo "APPLY SUMMARY: applied=${APPLIED_PATCHES} already_applied=${ALREADY_PATCHES} skipped_repos=${SKIPPED_REPOS} failed_repos=${FAILED_REPOS}"
fi
echo "========================================"

if [ "${FAILED_REPOS}" -gt 0 ]; then
    exit 1
fi
exit 0
