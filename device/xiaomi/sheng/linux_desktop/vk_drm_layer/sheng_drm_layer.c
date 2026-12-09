#define _GNU_SOURCE
#define VK_USE_PLATFORM_WAYLAND_KHR
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vk_layer.h>
#include <vulkan/vulkan.h>

#include "sheng_wayland_wsi.h"

#define SHENG_EXPORT __attribute__((visibility("default")))
#define SHENG_LAYER_NAME "VK_LAYER_SHENG_kgsl_drm"

static int debug_enabled(void) {
    static int cached = -1;
    if (cached < 0) {
        const char *e = getenv("SHENG_DRM_DEBUG");
        cached = (e && e[0] == '1') ? 1 : 0;
    }
    return cached;
}
#define DBG(fmt, ...) do { if (debug_enabled()) fprintf(stderr, "[sheng_drm] " fmt "\n", ##__VA_ARGS__); } while (0)

_Static_assert(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRM_PROPERTIES_EXT == 1000353000,
               "VkPhysicalDeviceDrmPropertiesEXT sType mismatch");

typedef struct InstanceData {
    void *dispatch_key;
    VkInstance instance;
    PFN_vkGetInstanceProcAddr next_gipa;
    PFN_GetPhysicalDeviceProcAddr next_gpdp;
    PFN_vkDestroyInstance next_destroy_instance;
    PFN_vkEnumerateDeviceExtensionProperties next_enum_dev_ext;
    PFN_vkGetPhysicalDeviceProperties next_get_pdev_props;
    PFN_vkGetPhysicalDeviceProperties2 next_get_pdev_props2;
    PFN_vkGetPhysicalDeviceProperties2KHR next_get_pdev_props2_khr;
    PFN_vkGetPhysicalDeviceSurfaceSupportKHR next_get_surface_support;
    PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR next_get_surface_caps;
    PFN_vkGetPhysicalDeviceSurfaceFormatsKHR next_get_surface_formats;
    PFN_vkGetPhysicalDeviceSurfacePresentModesKHR next_get_surface_present_modes;
    ShengWsiInstFuncs wsi;
    struct InstanceData *next;
} InstanceData;

typedef struct DeviceData {
    void *dispatch_key;
    VkDevice device;
    InstanceData *inst;
    PFN_vkGetDeviceProcAddr next_gdpa;
    PFN_vkDestroyDevice next_destroy_device;
    ShengWsiDevFuncs wsi;
    struct DeviceData *next;
} DeviceData;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static InstanceData *g_instances = NULL;
static DeviceData *g_devices = NULL;

static void *dispatch_key(const void *handle) {
    return *(void *const *)handle;
}

static InstanceData *find_instance_locked(const void *handle) {
    if (!handle) {
        return NULL;
    }
    void *key = dispatch_key(handle);
    for (InstanceData *it = g_instances; it != NULL; it = it->next) {
        if (it->dispatch_key == key) {
            return it;
        }
    }
    return NULL;
}

static InstanceData *find_instance(const void *handle) {
    pthread_mutex_lock(&g_lock);
    InstanceData *it = find_instance_locked(handle);
    pthread_mutex_unlock(&g_lock);
    return it;
}

static DeviceData *find_device_locked(const void *handle) {
    if (!handle) {
        return NULL;
    }
    void *key = dispatch_key(handle);
    for (DeviceData *it = g_devices; it != NULL; it = it->next) {
        if (it->dispatch_key == key) {
            return it;
        }
    }
    return NULL;
}

static VkLayerInstanceCreateInfo *find_instance_chain_info(const void *pNext) {
    const VkLayerInstanceCreateInfo *cur = (const VkLayerInstanceCreateInfo *)pNext;
    while (cur != NULL) {
        if (cur->sType == VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO &&
            cur->function == VK_LAYER_LINK_INFO) {
            return (VkLayerInstanceCreateInfo *)cur;
        }
        cur = (const VkLayerInstanceCreateInfo *)cur->pNext;
    }
    return NULL;
}

static VkLayerDeviceCreateInfo *find_device_chain_info(const void *pNext) {
    const VkLayerDeviceCreateInfo *cur = (const VkLayerDeviceCreateInfo *)pNext;
    while (cur != NULL) {
        if (cur->sType == VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO &&
            cur->function == VK_LAYER_LINK_INFO) {
            return (VkLayerDeviceCreateInfo *)cur;
        }
        cur = (const VkLayerDeviceCreateInfo *)cur->pNext;
    }
    return NULL;
}

static bool has_native_drm_ext(InstanceData *inst, VkPhysicalDevice physicalDevice) {
    if (!inst || !inst->next_enum_dev_ext) {
        return false;
    }
    uint32_t count = 0;
    if (inst->next_enum_dev_ext(physicalDevice, NULL, &count, NULL) != VK_SUCCESS || count == 0) {
        return false;
    }
    VkExtensionProperties *exts = (VkExtensionProperties *)calloc(count, sizeof(*exts));
    if (!exts) {
        return false;
    }
    VkResult res = inst->next_enum_dev_ext(physicalDevice, NULL, &count, exts);
    bool found = false;
    if (res == VK_SUCCESS || res == VK_INCOMPLETE) {
        for (uint32_t i = 0; i < count; ++i) {
            if (strcmp(exts[i].extensionName, VK_EXT_PHYSICAL_DEVICE_DRM_EXTENSION_NAME) == 0) {
                found = true;
                break;
            }
        }
    }
    free(exts);
    return found;
}

static bool is_cpu_device(InstanceData *inst, VkPhysicalDevice physicalDevice) {
    if (!inst || !inst->next_get_pdev_props) {
        return false;
    }
    VkPhysicalDeviceProperties props;
    memset(&props, 0, sizeof(props));
    inst->next_get_pdev_props(physicalDevice, &props);
    return props.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU;
}

static void populate_drm_props(VkPhysicalDeviceProperties2 *pProperties, bool native_drm) {
    if (!pProperties || pProperties->properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU) {
        return;
    }
    for (VkBaseOutStructure *ext = (VkBaseOutStructure *)pProperties->pNext; ext != NULL;
         ext = ext->pNext) {
        if (ext->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRM_PROPERTIES_EXT) {
            VkPhysicalDeviceDrmPropertiesEXT *drm = (VkPhysicalDeviceDrmPropertiesEXT *)ext;
            if (!native_drm || (!drm->hasPrimary && !drm->hasRender)) {
                drm->hasPrimary = VK_TRUE;
                drm->primaryMajor = 226;
                drm->primaryMinor = 0;
                drm->hasRender = VK_TRUE;
                drm->renderMajor = 226;
                drm->renderMinor = 128;
            }
        }
    }
}

SHENG_EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL
sheng_GetInstanceProcAddr(VkInstance instance, const char *pName);
SHENG_EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL
sheng_GetDeviceProcAddr(VkDevice device, const char *pName);
SHENG_EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL
sheng_GetPhysicalDeviceProcAddr(VkInstance instance, const char *pName);

static VKAPI_ATTR VkResult VKAPI_CALL sheng_CreateInstance(
    const VkInstanceCreateInfo *pCreateInfo,
    const VkAllocationCallbacks *pAllocator,
    VkInstance *pInstance) {
    if (!pCreateInfo || !pInstance) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    VkLayerInstanceCreateInfo *chain_info = find_instance_chain_info(pCreateInfo->pNext);
    if (!chain_info || !chain_info->u.pLayerInfo) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }

    PFN_vkGetInstanceProcAddr next_gipa = chain_info->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    PFN_GetPhysicalDeviceProcAddr next_gpdp =
        chain_info->u.pLayerInfo->pfnNextGetPhysicalDeviceProcAddr;
    chain_info->u.pLayerInfo = chain_info->u.pLayerInfo->pNext;

    if (!next_gipa) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    PFN_vkCreateInstance next_create_instance =
        (PFN_vkCreateInstance)next_gipa(VK_NULL_HANDLE, "vkCreateInstance");
    if (!next_create_instance) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }

    VkResult res = next_create_instance(pCreateInfo, pAllocator, pInstance);
    if (res != VK_SUCCESS) {
        return res;
    }

    InstanceData *data = (InstanceData *)calloc(1, sizeof(*data));
    if (!data) {
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    data->dispatch_key = dispatch_key(*pInstance);
    data->instance = *pInstance;
    data->next_gipa = next_gipa;
    data->next_gpdp = next_gpdp;
    data->next_destroy_instance =
        (PFN_vkDestroyInstance)next_gipa(*pInstance, "vkDestroyInstance");
    data->next_enum_dev_ext = (PFN_vkEnumerateDeviceExtensionProperties)next_gipa(
        *pInstance, "vkEnumerateDeviceExtensionProperties");
    data->next_get_pdev_props =
        (PFN_vkGetPhysicalDeviceProperties)next_gipa(*pInstance, "vkGetPhysicalDeviceProperties");
    data->next_get_pdev_props2 = (PFN_vkGetPhysicalDeviceProperties2)next_gipa(
        *pInstance, "vkGetPhysicalDeviceProperties2");
    data->next_get_pdev_props2_khr = (PFN_vkGetPhysicalDeviceProperties2KHR)next_gipa(
        *pInstance, "vkGetPhysicalDeviceProperties2KHR");
    data->next_get_surface_support = (PFN_vkGetPhysicalDeviceSurfaceSupportKHR)next_gipa(
        *pInstance, "vkGetPhysicalDeviceSurfaceSupportKHR");
    data->next_get_surface_caps = (PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR)next_gipa(
        *pInstance, "vkGetPhysicalDeviceSurfaceCapabilitiesKHR");
    data->next_get_surface_formats = (PFN_vkGetPhysicalDeviceSurfaceFormatsKHR)next_gipa(
        *pInstance, "vkGetPhysicalDeviceSurfaceFormatsKHR");
    data->next_get_surface_present_modes = (PFN_vkGetPhysicalDeviceSurfacePresentModesKHR)next_gipa(
        *pInstance, "vkGetPhysicalDeviceSurfacePresentModesKHR");
    data->wsi.get_mem_props = (PFN_vkGetPhysicalDeviceMemoryProperties)next_gipa(
        *pInstance, "vkGetPhysicalDeviceMemoryProperties");
    data->wsi.get_fmt_props2 = (PFN_vkGetPhysicalDeviceFormatProperties2)next_gipa(
        *pInstance, "vkGetPhysicalDeviceFormatProperties2");
    if (!data->wsi.get_fmt_props2) {
        data->wsi.get_fmt_props2 = (PFN_vkGetPhysicalDeviceFormatProperties2)next_gipa(
            *pInstance, "vkGetPhysicalDeviceFormatProperties2KHR");
    }
    data->wsi.next_create_wl_surface = (PFN_vkCreateWaylandSurfaceKHR)next_gipa(
        *pInstance, "vkCreateWaylandSurfaceKHR");
    data->wsi.next_destroy_surface = (PFN_vkDestroySurfaceKHR)next_gipa(
        *pInstance, "vkDestroySurfaceKHR");

    pthread_mutex_lock(&g_lock);
    data->next = g_instances;
    g_instances = data;
    pthread_mutex_unlock(&g_lock);
    DBG("CreateInstance inst=%p key=%p props2=%p props2khr=%p", (void *)*pInstance, data->dispatch_key,
        (void *)data->next_get_pdev_props2, (void *)data->next_get_pdev_props2_khr);

    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL sheng_DestroyInstance(
    VkInstance instance,
    const VkAllocationCallbacks *pAllocator) {
    if (!instance) {
        return;
    }
    void *key = dispatch_key(instance);
    PFN_vkDestroyInstance next_destroy = NULL;

    pthread_mutex_lock(&g_lock);
    InstanceData **pp = &g_instances;
    while (*pp != NULL) {
        if ((*pp)->dispatch_key == key) {
            InstanceData *victim = *pp;
            *pp = victim->next;
            next_destroy = victim->next_destroy_instance;
            free(victim);
            break;
        }
        pp = &(*pp)->next;
    }
    pthread_mutex_unlock(&g_lock);

    if (next_destroy) {
        sheng_wsi_cleanup_instance(instance);
        next_destroy(instance, pAllocator);
    }
}

static VKAPI_ATTR VkResult VKAPI_CALL sheng_CreateWaylandSurfaceKHR(
    VkInstance instance,
    const VkWaylandSurfaceCreateInfoKHR *pCreateInfo,
    const VkAllocationCallbacks *pAllocator,
    VkSurfaceKHR *pSurface) {
    InstanceData *inst = find_instance(instance);
    if (!inst || !inst->wsi.next_create_wl_surface || !pCreateInfo || !pSurface) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    if (!pCreateInfo->display || !pCreateInfo->surface) {
        DBG("CreateWaylandSurfaceKHR rejecting null display=%p or wl_surface=%p",
            (void *)pCreateInfo->display, (void *)pCreateInfo->surface);
        *pSurface = VK_NULL_HANDLE;
        return VK_ERROR_SURFACE_LOST_KHR;
    }
    VkResult res = inst->wsi.next_create_wl_surface(instance, pCreateInfo, pAllocator, pSurface);
    if (res == VK_SUCCESS) {
        sheng_wsi_register_surface(instance, *pSurface, pCreateInfo->display, pCreateInfo->surface);
    }
    return res;
}

static VKAPI_ATTR void VKAPI_CALL sheng_DestroySurfaceKHR(
    VkInstance instance,
    VkSurfaceKHR surface,
    const VkAllocationCallbacks *pAllocator) {
    if (!surface) {
        return;
    }
    sheng_wsi_unregister_surface(surface);
    InstanceData *inst = find_instance(instance);
    if (inst && inst->wsi.next_destroy_surface) {
        inst->wsi.next_destroy_surface(instance, surface, pAllocator);
    }
}

/*
 * Qt 6.8 QWaylandVulkanInstance::supportsPresent() calls
 * vkGetPhysicalDeviceSurfaceSupportKHR() without checking if surfaceForWindow()
 * returned VK_NULL_HANDLE (which happens transiently during popup reset when
 * wl_surface is NULL). libvulkan's terminator dereferences surface->platform
 * and SIGSEGVs. Guard all four VK_KHR_surface physical-device queries against
 * VK_NULL_HANDLE; for SurfaceSupportKHR on a non-CPU GPU, Qt has already
 * checked vkGetPhysicalDeviceWaylandPresentationSupportKHR() immediately prior,
 * so returning VK_TRUE preserves QRhi initialization while swapchain creation
 * cleanly waits for a live wl_surface.
 */
static VKAPI_ATTR VkResult VKAPI_CALL sheng_GetPhysicalDeviceSurfaceSupportKHR(
    VkPhysicalDevice physicalDevice,
    uint32_t queueFamilyIndex,
    VkSurfaceKHR surface,
    VkBool32 *pSupported) {
    if (!pSupported) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    InstanceData *inst = find_instance(physicalDevice);
    if (!surface) {
        *pSupported = (inst && !is_cpu_device(inst, physicalDevice)) ? VK_TRUE : VK_FALSE;
        DBG("GetPhysicalDeviceSurfaceSupportKHR null surface -> supported=%u", *pSupported);
        return VK_SUCCESS;
    }
    if (!inst || !inst->next_get_surface_support) {
        *pSupported = VK_FALSE;
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    return inst->next_get_surface_support(physicalDevice, queueFamilyIndex, surface, pSupported);
}

static VKAPI_ATTR VkResult VKAPI_CALL sheng_GetPhysicalDeviceSurfaceCapabilitiesKHR(
    VkPhysicalDevice physicalDevice,
    VkSurfaceKHR surface,
    VkSurfaceCapabilitiesKHR *pSurfaceCapabilities) {
    if (!surface) {
        return VK_ERROR_SURFACE_LOST_KHR;
    }
    InstanceData *inst = find_instance(physicalDevice);
    if (!inst || !inst->next_get_surface_caps) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    return inst->next_get_surface_caps(physicalDevice, surface, pSurfaceCapabilities);
}

static VKAPI_ATTR VkResult VKAPI_CALL sheng_GetPhysicalDeviceSurfaceFormatsKHR(
    VkPhysicalDevice physicalDevice,
    VkSurfaceKHR surface,
    uint32_t *pSurfaceFormatCount,
    VkSurfaceFormatKHR *pSurfaceFormats) {
    if (!surface) {
        if (pSurfaceFormatCount) {
            *pSurfaceFormatCount = 0;
        }
        return VK_ERROR_SURFACE_LOST_KHR;
    }
    InstanceData *inst = find_instance(physicalDevice);
    if (!inst || !inst->next_get_surface_formats) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    return inst->next_get_surface_formats(physicalDevice, surface, pSurfaceFormatCount, pSurfaceFormats);
}

static VKAPI_ATTR VkResult VKAPI_CALL sheng_GetPhysicalDeviceSurfacePresentModesKHR(
    VkPhysicalDevice physicalDevice,
    VkSurfaceKHR surface,
    uint32_t *pPresentModeCount,
    VkPresentModeKHR *pPresentModes) {
    if (!surface) {
        if (pPresentModeCount) {
            *pPresentModeCount = 0;
        }
        return VK_ERROR_SURFACE_LOST_KHR;
    }
    InstanceData *inst = find_instance(physicalDevice);
    if (!inst || !inst->next_get_surface_present_modes) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    return inst->next_get_surface_present_modes(physicalDevice, surface, pPresentModeCount, pPresentModes);
}

static VKAPI_ATTR VkResult VKAPI_CALL sheng_EnumerateDeviceExtensionProperties(
    VkPhysicalDevice physicalDevice,
    const char *pLayerName,
    uint32_t *pPropertyCount,
    VkExtensionProperties *pProperties) {
    if (!pPropertyCount) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    if (pLayerName != NULL && strcmp(pLayerName, SHENG_LAYER_NAME) == 0) {
        if (!pProperties) {
            *pPropertyCount = 1;
            return VK_SUCCESS;
        }
        if (*pPropertyCount == 0) {
            return VK_INCOMPLETE;
        }
        memset(&pProperties[0], 0, sizeof(pProperties[0]));
        snprintf(pProperties[0].extensionName, VK_MAX_EXTENSION_NAME_SIZE, "%s",
                 VK_EXT_PHYSICAL_DEVICE_DRM_EXTENSION_NAME);
        pProperties[0].specVersion = VK_EXT_PHYSICAL_DEVICE_DRM_SPEC_VERSION;
        *pPropertyCount = 1;
        return VK_SUCCESS;
    }

    InstanceData *inst = find_instance(physicalDevice);
    if (!inst || !inst->next_enum_dev_ext) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    if (pLayerName != NULL) {
        return inst->next_enum_dev_ext(physicalDevice, pLayerName, pPropertyCount, pProperties);
    }

    uint32_t next_count = 0;
    VkResult res = inst->next_enum_dev_ext(physicalDevice, NULL, &next_count, NULL);
    if (res != VK_SUCCESS) {
        return res;
    }

    VkExtensionProperties *tmp = NULL;
    if (next_count > 0) {
        tmp = (VkExtensionProperties *)calloc(next_count, sizeof(*tmp));
        if (!tmp) {
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        }
        res = inst->next_enum_dev_ext(physicalDevice, NULL, &next_count, tmp);
        if (res != VK_SUCCESS && res != VK_INCOMPLETE) {
            free(tmp);
            return res;
        }
    }

    bool already_present = false;
    for (uint32_t i = 0; i < next_count; ++i) {
        if (strcmp(tmp[i].extensionName, VK_EXT_PHYSICAL_DEVICE_DRM_EXTENSION_NAME) == 0) {
            already_present = true;
            break;
        }
    }

    bool should_add = !already_present && !is_cpu_device(inst, physicalDevice);
    uint32_t total = next_count + (should_add ? 1U : 0U);

    if (!pProperties) {
        *pPropertyCount = total;
        free(tmp);
        return VK_SUCCESS;
    }

    uint32_t cap = *pPropertyCount;
    uint32_t copied = cap < next_count ? cap : next_count;
    if (copied > 0) {
        memcpy(pProperties, tmp, copied * sizeof(*tmp));
    }
    if (should_add && cap > next_count) {
        memset(&pProperties[next_count], 0, sizeof(pProperties[next_count]));
        snprintf(pProperties[next_count].extensionName, VK_MAX_EXTENSION_NAME_SIZE, "%s",
                 VK_EXT_PHYSICAL_DEVICE_DRM_EXTENSION_NAME);
        pProperties[next_count].specVersion = VK_EXT_PHYSICAL_DEVICE_DRM_SPEC_VERSION;
        copied++;
    }
    *pPropertyCount = copied;
    free(tmp);
    return (copied < total) ? VK_INCOMPLETE : VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL sheng_GetPhysicalDeviceProperties2(
    VkPhysicalDevice physicalDevice,
    VkPhysicalDeviceProperties2 *pProperties) {
    InstanceData *inst = find_instance(physicalDevice);
    DBG("GetPhysicalDeviceProperties2 pdev=%p key=%p inst=%p", (void *)physicalDevice,
        physicalDevice ? dispatch_key(physicalDevice) : NULL, (void *)inst);
    if (!inst || !pProperties) {
        return;
    }
    bool native_drm = has_native_drm_ext(inst, physicalDevice);
    if (inst->next_get_pdev_props2) {
        inst->next_get_pdev_props2(physicalDevice, pProperties);
    } else if (inst->next_get_pdev_props2_khr) {
        inst->next_get_pdev_props2_khr(physicalDevice, pProperties);
    } else if (inst->next_get_pdev_props) {
        inst->next_get_pdev_props(physicalDevice, &pProperties->properties);
    }
    DBG("  devType=%d vendor=0x%x native_drm=%d", pProperties->properties.deviceType,
        pProperties->properties.vendorID, native_drm);
    populate_drm_props(pProperties, native_drm);
}

static VKAPI_ATTR void VKAPI_CALL sheng_GetPhysicalDeviceProperties2KHR(
    VkPhysicalDevice physicalDevice,
    VkPhysicalDeviceProperties2 *pProperties) {
    InstanceData *inst = find_instance(physicalDevice);
    DBG("GetPhysicalDeviceProperties2KHR pdev=%p key=%p inst=%p", (void *)physicalDevice,
        physicalDevice ? dispatch_key(physicalDevice) : NULL, (void *)inst);
    if (!inst || !pProperties) {
        return;
    }
    bool native_drm = has_native_drm_ext(inst, physicalDevice);
    if (inst->next_get_pdev_props2_khr) {
        inst->next_get_pdev_props2_khr(physicalDevice, pProperties);
    } else if (inst->next_get_pdev_props2) {
        inst->next_get_pdev_props2(physicalDevice, pProperties);
    } else if (inst->next_get_pdev_props) {
        inst->next_get_pdev_props(physicalDevice, &pProperties->properties);
    }
    DBG("  KHR devType=%d vendor=0x%x native_drm=%d", pProperties->properties.deviceType,
        pProperties->properties.vendorID, native_drm);
    populate_drm_props(pProperties, native_drm);
}

static VKAPI_ATTR VkResult VKAPI_CALL sheng_CreateDevice(
    VkPhysicalDevice physicalDevice,
    const VkDeviceCreateInfo *pCreateInfo,
    const VkAllocationCallbacks *pAllocator,
    VkDevice *pDevice) {
    if (!pCreateInfo || !pDevice) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    VkLayerDeviceCreateInfo *chain_info = find_device_chain_info(pCreateInfo->pNext);
    if (!chain_info || !chain_info->u.pLayerInfo) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }

    PFN_vkGetInstanceProcAddr next_gipa = chain_info->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    PFN_vkGetDeviceProcAddr next_gdpa = chain_info->u.pLayerInfo->pfnNextGetDeviceProcAddr;
    chain_info->u.pLayerInfo = chain_info->u.pLayerInfo->pNext;

    if (!next_gipa || !next_gdpa) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }

    InstanceData *inst = find_instance(physicalDevice);
    VkInstance vk_inst = inst ? inst->instance : VK_NULL_HANDLE;
    PFN_vkCreateDevice next_create_device =
        (PFN_vkCreateDevice)next_gipa(vk_inst, "vkCreateDevice");
    if (!next_create_device) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }

    VkDeviceCreateInfo mod = *pCreateInfo;
    const char **filtered = NULL;
    bool strip_drm = !has_native_drm_ext(inst, physicalDevice);
    bool wants_swapchain = false;
    for (uint32_t i = 0; i < pCreateInfo->enabledExtensionCount && pCreateInfo->ppEnabledExtensionNames; ++i) {
        if (pCreateInfo->ppEnabledExtensionNames[i] &&
            strcmp(pCreateInfo->ppEnabledExtensionNames[i], VK_KHR_SWAPCHAIN_EXTENSION_NAME) == 0) {
            wants_swapchain = true;
            break;
        }
    }

    static const char *kWsiExts[] = {
        VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME,
        VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME,
        VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME,
    };
    bool add_wsi_ext[3] = { false, false, false };
    uint32_t extra_wsi_cnt = 0;
    bool dmabuf_exts_avail = false;

    if (wants_swapchain && !is_cpu_device(inst, physicalDevice) && inst && inst->next_enum_dev_ext) {
        uint32_t avail_cnt = 0;
        if (inst->next_enum_dev_ext(physicalDevice, NULL, &avail_cnt, NULL) == VK_SUCCESS && avail_cnt > 0) {
            VkExtensionProperties *avail = (VkExtensionProperties *)calloc(avail_cnt, sizeof(*avail));
            if (avail) {
                if (inst->next_enum_dev_ext(physicalDevice, NULL, &avail_cnt, avail) == VK_SUCCESS) {
                    bool supported[3] = { false, false, false };
                    for (uint32_t a = 0; a < avail_cnt; ++a) {
                        for (int k = 0; k < 3; ++k) {
                            if (strcmp(avail[a].extensionName, kWsiExts[k]) == 0) supported[k] = true;
                        }
                    }
                    if (supported[0] && supported[1] && supported[2]) {
                        dmabuf_exts_avail = true;
                        for (int k = 0; k < 3; ++k) {
                            bool present = false;
                            for (uint32_t i = 0; i < pCreateInfo->enabledExtensionCount && pCreateInfo->ppEnabledExtensionNames; ++i) {
                                if (pCreateInfo->ppEnabledExtensionNames[i] &&
                                    strcmp(pCreateInfo->ppEnabledExtensionNames[i], kWsiExts[k]) == 0) {
                                    present = true;
                                    break;
                                }
                            }
                            if (!present) {
                                add_wsi_ext[k] = true;
                                extra_wsi_cnt++;
                            }
                        }
                    }
                }
                free(avail);
            }
        }
    }

    if ((strip_drm && pCreateInfo->enabledExtensionCount > 0 && pCreateInfo->ppEnabledExtensionNames != NULL) ||
        extra_wsi_cnt > 0) {
        uint32_t max_exts = pCreateInfo->enabledExtensionCount + extra_wsi_cnt;
        filtered = (const char **)calloc(max_exts ? max_exts : 1, sizeof(const char *));
        if (!filtered) {
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        }
        uint32_t out_count = 0;
        for (uint32_t i = 0; i < pCreateInfo->enabledExtensionCount && pCreateInfo->ppEnabledExtensionNames; ++i) {
            const char *name = pCreateInfo->ppEnabledExtensionNames[i];
            if (strip_drm && name && strcmp(name, VK_EXT_PHYSICAL_DEVICE_DRM_EXTENSION_NAME) == 0) {
                continue;
            }
            filtered[out_count++] = name;
        }
        for (int k = 0; k < 3; ++k) {
            if (add_wsi_ext[k]) {
                filtered[out_count++] = kWsiExts[k];
            }
        }
        mod.enabledExtensionCount = out_count;
        mod.ppEnabledExtensionNames = out_count > 0 ? filtered : NULL;
    }

    VkResult res = next_create_device(physicalDevice, &mod, pAllocator, pDevice);
    free(filtered);
    if (res != VK_SUCCESS) {
        return res;
    }

    DeviceData *dev = (DeviceData *)calloc(1, sizeof(*dev));
    if (!dev) {
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    dev->dispatch_key = dispatch_key(*pDevice);
    dev->device = *pDevice;
    dev->inst = inst;
    dev->next_gdpa = next_gdpa;
    dev->next_destroy_device = (PFN_vkDestroyDevice)next_gdpa(*pDevice, "vkDestroyDevice");

    dev->wsi.physical_device = physicalDevice;
    dev->wsi.device = *pDevice;
    dev->wsi.gfx_queue_family = (pCreateInfo->queueCreateInfoCount > 0 && pCreateInfo->pQueueCreateInfos)
        ? pCreateInfo->pQueueCreateInfos[0].queueFamilyIndex : 0;
    dev->wsi.get_device_queue = (PFN_vkGetDeviceQueue)next_gdpa(*pDevice, "vkGetDeviceQueue");
    dev->wsi.dev_wait_idle = (PFN_vkDeviceWaitIdle)next_gdpa(*pDevice, "vkDeviceWaitIdle");
    dev->wsi.create_image = (PFN_vkCreateImage)next_gdpa(*pDevice, "vkCreateImage");
    dev->wsi.destroy_image = (PFN_vkDestroyImage)next_gdpa(*pDevice, "vkDestroyImage");
    dev->wsi.get_image_mem_reqs = (PFN_vkGetImageMemoryRequirements)next_gdpa(*pDevice, "vkGetImageMemoryRequirements");
    dev->wsi.alloc_mem = (PFN_vkAllocateMemory)next_gdpa(*pDevice, "vkAllocateMemory");
    dev->wsi.free_mem = (PFN_vkFreeMemory)next_gdpa(*pDevice, "vkFreeMemory");
    dev->wsi.bind_image_mem = (PFN_vkBindImageMemory)next_gdpa(*pDevice, "vkBindImageMemory");
    dev->wsi.get_memory_fd = (PFN_vkGetMemoryFdKHR)next_gdpa(*pDevice, "vkGetMemoryFdKHR");
    dev->wsi.get_img_drm_mod_props =
        (PFN_vkGetImageDrmFormatModifierPropertiesEXT)next_gdpa(*pDevice, "vkGetImageDrmFormatModifierPropertiesEXT");
    dev->wsi.get_img_subres_layout = (PFN_vkGetImageSubresourceLayout)next_gdpa(*pDevice, "vkGetImageSubresourceLayout");
    dev->wsi.create_fence = (PFN_vkCreateFence)next_gdpa(*pDevice, "vkCreateFence");
    dev->wsi.destroy_fence = (PFN_vkDestroyFence)next_gdpa(*pDevice, "vkDestroyFence");
    dev->wsi.reset_fences = (PFN_vkResetFences)next_gdpa(*pDevice, "vkResetFences");
    dev->wsi.wait_fences = (PFN_vkWaitForFences)next_gdpa(*pDevice, "vkWaitForFences");
    dev->wsi.get_fence_status = (PFN_vkGetFenceStatus)next_gdpa(*pDevice, "vkGetFenceStatus");
    dev->wsi.queue_submit = (PFN_vkQueueSubmit)next_gdpa(*pDevice, "vkQueueSubmit");
    dev->wsi.next_create_swapchain = (PFN_vkCreateSwapchainKHR)next_gdpa(*pDevice, "vkCreateSwapchainKHR");
    dev->wsi.next_destroy_swapchain = (PFN_vkDestroySwapchainKHR)next_gdpa(*pDevice, "vkDestroySwapchainKHR");
    dev->wsi.next_get_swapchain_images = (PFN_vkGetSwapchainImagesKHR)next_gdpa(*pDevice, "vkGetSwapchainImagesKHR");
    dev->wsi.next_acquire_next_image = (PFN_vkAcquireNextImageKHR)next_gdpa(*pDevice, "vkAcquireNextImageKHR");
    dev->wsi.next_acquire_next_image2 = (PFN_vkAcquireNextImage2KHR)next_gdpa(*pDevice, "vkAcquireNextImage2KHR");
    dev->wsi.next_queue_present = (PFN_vkQueuePresentKHR)next_gdpa(*pDevice, "vkQueuePresentKHR");
    dev->wsi.dmabuf_wsi_ready = dmabuf_exts_avail && inst && inst->wsi.get_mem_props && inst->wsi.get_fmt_props2 &&
        dev->wsi.get_device_queue && dev->wsi.create_image && dev->wsi.alloc_mem && dev->wsi.bind_image_mem &&
        dev->wsi.get_memory_fd && dev->wsi.get_img_drm_mod_props && dev->wsi.get_img_subres_layout &&
        dev->wsi.create_fence && dev->wsi.wait_fences && dev->wsi.queue_submit && dev->wsi.next_create_swapchain;

    pthread_mutex_lock(&g_lock);
    dev->next = g_devices;
    g_devices = dev;
    pthread_mutex_unlock(&g_lock);

    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL sheng_DestroyDevice(
    VkDevice device,
    const VkAllocationCallbacks *pAllocator) {
    if (!device) {
        return;
    }
    void *key = dispatch_key(device);
    PFN_vkDestroyDevice next_destroy = NULL;

    pthread_mutex_lock(&g_lock);
    DeviceData **pp = &g_devices;
    while (*pp != NULL) {
        if ((*pp)->dispatch_key == key) {
            DeviceData *victim = *pp;
            *pp = victim->next;
            next_destroy = victim->next_destroy_device;
            free(victim);
            break;
        }
        pp = &(*pp)->next;
    }
    pthread_mutex_unlock(&g_lock);

    if (next_destroy) {
        sheng_wsi_cleanup_device(device);
        next_destroy(device, pAllocator);
    }
}

static DeviceData *find_device(const void *handle) {
    pthread_mutex_lock(&g_lock);
    DeviceData *d = find_device_locked(handle);
    pthread_mutex_unlock(&g_lock);
    return d;
}

static VKAPI_ATTR VkResult VKAPI_CALL sheng_CreateSwapchainKHR(
    VkDevice device,
    const VkSwapchainCreateInfoKHR *pCreateInfo,
    const VkAllocationCallbacks *pAllocator,
    VkSwapchainKHR *pSwapchain) {
    DeviceData *dev = find_device(device);
    if (!dev || !dev->wsi.next_create_swapchain) return VK_ERROR_INITIALIZATION_FAILED;
    if (!dev->inst) {
        return dev->wsi.next_create_swapchain(device, pCreateInfo, pAllocator, pSwapchain);
    }
    return sheng_wsi_create_swapchain(&dev->inst->wsi, &dev->wsi, pCreateInfo, pAllocator, pSwapchain);
}

static VKAPI_ATTR void VKAPI_CALL sheng_DestroySwapchainKHR(
    VkDevice device,
    VkSwapchainKHR swapchain,
    const VkAllocationCallbacks *pAllocator) {
    DeviceData *dev = find_device(device);
    if (!dev) return;
    if (sheng_wsi_destroy_swapchain(&dev->wsi, swapchain, pAllocator)) return;
    if (dev->wsi.next_destroy_swapchain) {
        dev->wsi.next_destroy_swapchain(device, swapchain, pAllocator);
    }
}

static VKAPI_ATTR VkResult VKAPI_CALL sheng_GetSwapchainImagesKHR(
    VkDevice device,
    VkSwapchainKHR swapchain,
    uint32_t *pSwapchainImageCount,
    VkImage *pSwapchainImages) {
    VkResult res = VK_SUCCESS;
    if (sheng_wsi_get_swapchain_images(swapchain, pSwapchainImageCount, pSwapchainImages, &res)) {
        return res;
    }
    DeviceData *dev = find_device(device);
    if (!dev || !dev->wsi.next_get_swapchain_images) return VK_ERROR_INITIALIZATION_FAILED;
    return dev->wsi.next_get_swapchain_images(device, swapchain, pSwapchainImageCount, pSwapchainImages);
}

static VKAPI_ATTR VkResult VKAPI_CALL sheng_AcquireNextImageKHR(
    VkDevice device,
    VkSwapchainKHR swapchain,
    uint64_t timeout,
    VkSemaphore semaphore,
    VkFence fence,
    uint32_t *pImageIndex) {
    DeviceData *dev = find_device(device);
    if (!dev) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult res = VK_SUCCESS;
    if (sheng_wsi_acquire_next_image(&dev->wsi, swapchain, timeout, semaphore, fence, pImageIndex, &res)) {
        return res;
    }
    if (!dev->wsi.next_acquire_next_image) return VK_ERROR_INITIALIZATION_FAILED;
    return dev->wsi.next_acquire_next_image(device, swapchain, timeout, semaphore, fence, pImageIndex);
}

static VKAPI_ATTR VkResult VKAPI_CALL sheng_AcquireNextImage2KHR(
    VkDevice device,
    const VkAcquireNextImageInfoKHR *pAcquireInfo,
    uint32_t *pImageIndex) {
    DeviceData *dev = find_device(device);
    if (!dev || !pAcquireInfo) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult res = VK_SUCCESS;
    if (sheng_wsi_acquire_next_image(&dev->wsi, pAcquireInfo->swapchain, pAcquireInfo->timeout,
                                     pAcquireInfo->semaphore, pAcquireInfo->fence, pImageIndex, &res)) {
        return res;
    }
    if (!dev->wsi.next_acquire_next_image2) return VK_ERROR_INITIALIZATION_FAILED;
    return dev->wsi.next_acquire_next_image2(device, pAcquireInfo, pImageIndex);
}

static VKAPI_ATTR VkResult VKAPI_CALL sheng_QueuePresentKHR(
    VkQueue queue,
    const VkPresentInfoKHR *pPresentInfo) {
    DeviceData *dev = find_device(queue);
    if (!dev) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult res = VK_SUCCESS;
    if (sheng_wsi_queue_present(&dev->wsi, queue, pPresentInfo, &res)) {
        return res;
    }
    if (!dev->wsi.next_queue_present) return VK_ERROR_INITIALIZATION_FAILED;
    return dev->wsi.next_queue_present(queue, pPresentInfo);
}

SHENG_EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL
sheng_GetPhysicalDeviceProcAddr(VkInstance instance, const char *pName) {
    if (!pName) {
        return NULL;
    }
    if (strcmp(pName, "vkEnumerateDeviceExtensionProperties") == 0) {
        return (PFN_vkVoidFunction)sheng_EnumerateDeviceExtensionProperties;
    }
    if (strcmp(pName, "vkGetPhysicalDeviceProperties2") == 0) {
        return (PFN_vkVoidFunction)sheng_GetPhysicalDeviceProperties2;
    }
    if (strcmp(pName, "vkGetPhysicalDeviceProperties2KHR") == 0) {
        return (PFN_vkVoidFunction)sheng_GetPhysicalDeviceProperties2KHR;
    }
    if (strcmp(pName, "vkCreateDevice") == 0) {
        return (PFN_vkVoidFunction)sheng_CreateDevice;
    }
    if (strcmp(pName, "vkGetPhysicalDeviceSurfaceSupportKHR") == 0) {
        return (PFN_vkVoidFunction)sheng_GetPhysicalDeviceSurfaceSupportKHR;
    }
    if (strcmp(pName, "vkGetPhysicalDeviceSurfaceCapabilitiesKHR") == 0) {
        return (PFN_vkVoidFunction)sheng_GetPhysicalDeviceSurfaceCapabilitiesKHR;
    }
    if (strcmp(pName, "vkGetPhysicalDeviceSurfaceFormatsKHR") == 0) {
        return (PFN_vkVoidFunction)sheng_GetPhysicalDeviceSurfaceFormatsKHR;
    }
    if (strcmp(pName, "vkGetPhysicalDeviceSurfacePresentModesKHR") == 0) {
        return (PFN_vkVoidFunction)sheng_GetPhysicalDeviceSurfacePresentModesKHR;
    }

    InstanceData *inst = find_instance(instance);
    if (inst && inst->next_gpdp) {
        return inst->next_gpdp(instance, pName);
    }
    return NULL;
}

SHENG_EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL
sheng_GetDeviceProcAddr(VkDevice device, const char *pName) {
    if (!pName) {
        return NULL;
    }
    if (strcmp(pName, "vkGetDeviceProcAddr") == 0) {
        return (PFN_vkVoidFunction)sheng_GetDeviceProcAddr;
    }
    if (strcmp(pName, "vkDestroyDevice") == 0) {
        return (PFN_vkVoidFunction)sheng_DestroyDevice;
    }
    if (strcmp(pName, "vkCreateSwapchainKHR") == 0) {
        return (PFN_vkVoidFunction)sheng_CreateSwapchainKHR;
    }
    if (strcmp(pName, "vkDestroySwapchainKHR") == 0) {
        return (PFN_vkVoidFunction)sheng_DestroySwapchainKHR;
    }
    if (strcmp(pName, "vkGetSwapchainImagesKHR") == 0) {
        return (PFN_vkVoidFunction)sheng_GetSwapchainImagesKHR;
    }
    if (strcmp(pName, "vkAcquireNextImageKHR") == 0) {
        return (PFN_vkVoidFunction)sheng_AcquireNextImageKHR;
    }
    if (strcmp(pName, "vkAcquireNextImage2KHR") == 0) {
        return (PFN_vkVoidFunction)sheng_AcquireNextImage2KHR;
    }
    if (strcmp(pName, "vkQueuePresentKHR") == 0) {
        return (PFN_vkVoidFunction)sheng_QueuePresentKHR;
    }

    pthread_mutex_lock(&g_lock);
    DeviceData *dev = find_device_locked(device);
    PFN_vkGetDeviceProcAddr next_gdpa = dev ? dev->next_gdpa : NULL;
    pthread_mutex_unlock(&g_lock);

    if (next_gdpa) {
        return next_gdpa(device, pName);
    }
    return NULL;
}

SHENG_EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL
sheng_GetInstanceProcAddr(VkInstance instance, const char *pName) {
    if (!pName) {
        return NULL;
    }
    if (strcmp(pName, "vkGetInstanceProcAddr") == 0) {
        return (PFN_vkVoidFunction)sheng_GetInstanceProcAddr;
    }
    if (strcmp(pName, "vkCreateInstance") == 0) {
        return (PFN_vkVoidFunction)sheng_CreateInstance;
    }
    if (!instance) {
        return NULL;
    }
    if (strcmp(pName, "vkDestroyInstance") == 0) {
        return (PFN_vkVoidFunction)sheng_DestroyInstance;
    }
    if (strcmp(pName, "vkEnumerateDeviceExtensionProperties") == 0) {
        return (PFN_vkVoidFunction)sheng_EnumerateDeviceExtensionProperties;
    }
    if (strcmp(pName, "vkGetPhysicalDeviceProperties2") == 0) {
        return (PFN_vkVoidFunction)sheng_GetPhysicalDeviceProperties2;
    }
    if (strcmp(pName, "vkGetPhysicalDeviceProperties2KHR") == 0) {
        return (PFN_vkVoidFunction)sheng_GetPhysicalDeviceProperties2KHR;
    }
    if (strcmp(pName, "vkCreateDevice") == 0) {
        return (PFN_vkVoidFunction)sheng_CreateDevice;
    }
    if (strcmp(pName, "vkGetPhysicalDeviceSurfaceSupportKHR") == 0) {
        return (PFN_vkVoidFunction)sheng_GetPhysicalDeviceSurfaceSupportKHR;
    }
    if (strcmp(pName, "vkGetPhysicalDeviceSurfaceCapabilitiesKHR") == 0) {
        return (PFN_vkVoidFunction)sheng_GetPhysicalDeviceSurfaceCapabilitiesKHR;
    }
    if (strcmp(pName, "vkGetPhysicalDeviceSurfaceFormatsKHR") == 0) {
        return (PFN_vkVoidFunction)sheng_GetPhysicalDeviceSurfaceFormatsKHR;
    }
    if (strcmp(pName, "vkGetPhysicalDeviceSurfacePresentModesKHR") == 0) {
        return (PFN_vkVoidFunction)sheng_GetPhysicalDeviceSurfacePresentModesKHR;
    }
    if (strcmp(pName, "vkGetDeviceProcAddr") == 0) {
        return (PFN_vkVoidFunction)sheng_GetDeviceProcAddr;
    }
    if (strcmp(pName, "vkDestroyDevice") == 0) {
        return (PFN_vkVoidFunction)sheng_DestroyDevice;
    }
    if (strcmp(pName, "vkCreateWaylandSurfaceKHR") == 0) {
        return (PFN_vkVoidFunction)sheng_CreateWaylandSurfaceKHR;
    }
    if (strcmp(pName, "vkDestroySurfaceKHR") == 0) {
        return (PFN_vkVoidFunction)sheng_DestroySurfaceKHR;
    }
    if (strcmp(pName, "vkGetPhysicalDeviceSurfaceSupportKHR") == 0) {
        return (PFN_vkVoidFunction)sheng_GetPhysicalDeviceSurfaceSupportKHR;
    }
    if (strcmp(pName, "vkGetPhysicalDeviceSurfaceCapabilitiesKHR") == 0) {
        return (PFN_vkVoidFunction)sheng_GetPhysicalDeviceSurfaceCapabilitiesKHR;
    }
    if (strcmp(pName, "vkGetPhysicalDeviceSurfaceFormatsKHR") == 0) {
        return (PFN_vkVoidFunction)sheng_GetPhysicalDeviceSurfaceFormatsKHR;
    }
    if (strcmp(pName, "vkGetPhysicalDeviceSurfacePresentModesKHR") == 0) {
        return (PFN_vkVoidFunction)sheng_GetPhysicalDeviceSurfacePresentModesKHR;
    }
    if (strcmp(pName, "vkCreateSwapchainKHR") == 0) {
        return (PFN_vkVoidFunction)sheng_CreateSwapchainKHR;
    }
    if (strcmp(pName, "vkDestroySwapchainKHR") == 0) {
        return (PFN_vkVoidFunction)sheng_DestroySwapchainKHR;
    }
    if (strcmp(pName, "vkGetSwapchainImagesKHR") == 0) {
        return (PFN_vkVoidFunction)sheng_GetSwapchainImagesKHR;
    }
    if (strcmp(pName, "vkAcquireNextImageKHR") == 0) {
        return (PFN_vkVoidFunction)sheng_AcquireNextImageKHR;
    }
    if (strcmp(pName, "vkAcquireNextImage2KHR") == 0) {
        return (PFN_vkVoidFunction)sheng_AcquireNextImage2KHR;
    }
    if (strcmp(pName, "vkQueuePresentKHR") == 0) {
        return (PFN_vkVoidFunction)sheng_QueuePresentKHR;
    }

    InstanceData *inst = find_instance(instance);
    if (inst && inst->next_gipa) {
        return inst->next_gipa(instance, pName);
    }
    return NULL;
}

SHENG_EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL
vk_layerGetPhysicalDeviceProcAddr(VkInstance instance, const char *pName) {
    return sheng_GetPhysicalDeviceProcAddr(instance, pName);
}

SHENG_EXPORT VKAPI_ATTR VkResult VKAPI_CALL
vkNegotiateLoaderLayerInterfaceVersion(VkNegotiateLayerInterface *pVersionStruct) {
    if (!pVersionStruct || pVersionStruct->sType != LAYER_NEGOTIATE_INTERFACE_STRUCT) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    if (pVersionStruct->loaderLayerInterfaceVersion > CURRENT_LOADER_LAYER_INTERFACE_VERSION) {
        pVersionStruct->loaderLayerInterfaceVersion = CURRENT_LOADER_LAYER_INTERFACE_VERSION;
    }
    if (pVersionStruct->loaderLayerInterfaceVersion >= 2) {
        pVersionStruct->pfnGetInstanceProcAddr = sheng_GetInstanceProcAddr;
        pVersionStruct->pfnGetDeviceProcAddr = sheng_GetDeviceProcAddr;
        pVersionStruct->pfnGetPhysicalDeviceProcAddr = sheng_GetPhysicalDeviceProcAddr;
    }
    return VK_SUCCESS;
}
