#ifndef SHENG_WAYLAND_WSI_H
#define SHENG_WAYLAND_WSI_H

#define VK_USE_PLATFORM_WAYLAND_KHR
#include <stdbool.h>
#include <stdint.h>
#include <vulkan/vulkan.h>

typedef struct ShengWsiInstFuncs {
    PFN_vkGetPhysicalDeviceMemoryProperties get_mem_props;
    PFN_vkGetPhysicalDeviceFormatProperties2 get_fmt_props2;
    PFN_vkCreateWaylandSurfaceKHR next_create_wl_surface;
    PFN_vkDestroySurfaceKHR next_destroy_surface;
} ShengWsiInstFuncs;

typedef struct ShengWsiDevFuncs {
    VkPhysicalDevice physical_device;
    VkDevice device;
    uint32_t gfx_queue_family;
    bool dmabuf_wsi_ready;

    PFN_vkGetDeviceQueue get_device_queue;
    PFN_vkDeviceWaitIdle dev_wait_idle;
    PFN_vkCreateImage create_image;
    PFN_vkDestroyImage destroy_image;
    PFN_vkGetImageMemoryRequirements get_image_mem_reqs;
    PFN_vkAllocateMemory alloc_mem;
    PFN_vkFreeMemory free_mem;
    PFN_vkBindImageMemory bind_image_mem;
    PFN_vkGetMemoryFdKHR get_memory_fd;
    PFN_vkGetImageDrmFormatModifierPropertiesEXT get_img_drm_mod_props;
    PFN_vkGetImageSubresourceLayout get_img_subres_layout;
    PFN_vkCreateFence create_fence;
    PFN_vkDestroyFence destroy_fence;
    PFN_vkResetFences reset_fences;
    PFN_vkWaitForFences wait_fences;
    PFN_vkGetFenceStatus get_fence_status;
    PFN_vkQueueSubmit queue_submit;

    PFN_vkCreateSwapchainKHR next_create_swapchain;
    PFN_vkDestroySwapchainKHR next_destroy_swapchain;
    PFN_vkGetSwapchainImagesKHR next_get_swapchain_images;
    PFN_vkAcquireNextImageKHR next_acquire_next_image;
    PFN_vkAcquireNextImage2KHR next_acquire_next_image2;
    PFN_vkQueuePresentKHR next_queue_present;
} ShengWsiDevFuncs;

void sheng_wsi_register_surface(VkInstance instance, VkSurfaceKHR surface,
                                struct wl_display *display, struct wl_surface *wl_surf);
void sheng_wsi_unregister_surface(VkSurfaceKHR surface);
void sheng_wsi_cleanup_instance(VkInstance instance);
void sheng_wsi_cleanup_device(VkDevice device);

VkResult sheng_wsi_create_swapchain(const ShengWsiInstFuncs *inst_fn,
                                    const ShengWsiDevFuncs *dev_fn,
                                    const VkSwapchainCreateInfoKHR *pCreateInfo,
                                    const VkAllocationCallbacks *pAllocator,
                                    VkSwapchainKHR *pSwapchain);

bool sheng_wsi_destroy_swapchain(const ShengWsiDevFuncs *dev_fn,
                                 VkSwapchainKHR swapchain,
                                 const VkAllocationCallbacks *pAllocator);

bool sheng_wsi_get_swapchain_images(VkSwapchainKHR swapchain,
                                    uint32_t *pSwapchainImageCount,
                                    VkImage *pSwapchainImages,
                                    VkResult *out_res);

bool sheng_wsi_acquire_next_image(const ShengWsiDevFuncs *dev_fn,
                                  VkSwapchainKHR swapchain,
                                  uint64_t timeout,
                                  VkSemaphore semaphore,
                                  VkFence fence,
                                  uint32_t *pImageIndex,
                                  VkResult *out_res);

bool sheng_wsi_queue_present(const ShengWsiDevFuncs *dev_fn,
                             VkQueue queue,
                             const VkPresentInfoKHR *pPresentInfo,
                             VkResult *out_res);

#endif /* SHENG_WAYLAND_WSI_H */
