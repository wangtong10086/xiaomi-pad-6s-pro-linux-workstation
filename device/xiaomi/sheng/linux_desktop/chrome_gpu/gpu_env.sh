#!/bin/sh
# GPU offload & native Turnip Vulkan environment for Xiaomi Pad 6S Pro (sheng, Adreno 740).
# Sourced by start-sheng-gui.sh (owned by Item #3).
# Optional role selector before sourcing:
#   SHENG_GPU_ENV_ROLE=compositor  -> skips QSG_RHI_BACKEND=vulkan (KWin QuickSceneView uses GL)
#   SHENG_GPU_ENV_ROLE=session     -> enables QSG_RHI_BACKEND=vulkan for KDE Plasma / Qt6 apps (default)

export ENABLE_SHENG_DRM_LAYER=1
export VK_ICD_FILENAMES="/usr/share/vulkan/icd.d/freedreno_icd.json"
export MESA_LOADER_DRIVER_OVERRIDE=zink
export MESA_SHADER_CACHE_MAX_SIZE="${MESA_SHADER_CACHE_MAX_SIZE:-2G}"
export SHENG_VK_DMABUF_WSI="${SHENG_VK_DMABUF_WSI:-1}"

# Native Qt6 Quick / Kirigami / Plasma 6 Vulkan RHI directly on Turnip Adreno 740
# (bypasses Mesa Zink OpenGL->Vulkan CPU translation + zfq0 thread; zero-copy UBWC dmabuf via vk_drm_layer).
# Any legacy Qt6 app needing OpenGL can opt out with: QSG_RHI_BACKEND=opengl <app>
if [ "${SHENG_GPU_ENV_ROLE:-session}" != "compositor" ]; then
    if [ -z "${QSG_RHI_BACKEND:-}" ]; then
        export QSG_RHI_BACKEND=vulkan
    fi
fi

# Kernel 5.15 DMA_BUF_IOCTL_EXPORT_SYNC_FILE ENOTTY fix (prevents Mesa 25.0.7 dmabuf FD leaks)
if [ -r /usr/local/lib/libShengDrmSyncFix.so ]; then
    case ":${LD_PRELOAD:-}:" in
        *:/usr/local/lib/libShengDrmSyncFix.so:*) ;;
        *) export LD_PRELOAD="/usr/local/lib/libShengDrmSyncFix.so${LD_PRELOAD:+:${LD_PRELOAD}}" ;;
    esac
fi

# Disable AT-SPI accessibility IPC churn on Qt/GTK toolkits
export NO_AT_BRIDGE=1
export QT_LINUX_ACCESSIBILITY_ALWAYS_ON=0
