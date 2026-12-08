#define _GNU_SOURCE
#include "vk_blit.h"
#include "vaapi_driver.h"

#include <dlfcn.h>
#include <drm/drm_fourcc.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <vulkan/vulkan.h>

#define VK_BLIT_CACHE_SIZE 96
#define VK_BLIT_RING_SIZE  8

typedef struct {
    bool in_use;
    uint64_t ino;
    uint32_t size;
    VkBuffer buf;
    VkDeviceMemory mem;
    uint64_t last_used;
    /* Optional cached plane images for P010->NV12 hardware vkCmdBlitImage */
    VkImage y_img;
    VkImage uv_img;
    uint32_t img_w;
    uint32_t img_h;
    uint32_t img_stride;
    uint32_t img_uv_off;
    bool img_is_p010;
} CachedBuf;

typedef struct {
    bool active;
    uint64_t seq;
    VkCommandBuffer cmd;
    VkFence fence;
    vk_blit_done_cb_t done_cb;
    void *cb_user;
    int cap_slot;
} BlitJob;

struct ShengVkBlit {
    void *vk_lib;
    VkInstance instance;
    VkPhysicalDevice phys;
    VkDevice dev;
    VkQueue queue;
    uint32_t queue_family;
    VkCommandPool pool;
    VkPhysicalDeviceMemoryProperties mem_props;
    bool has_drm_mod;
    bool p010_blit_supported;

    PFN_vkGetInstanceProcAddr pfn_gipa;
    PFN_vkGetDeviceProcAddr pfn_gdpa;
    PFN_vkDestroyInstance pfn_destroy_inst;
    PFN_vkDestroyDevice pfn_destroy_dev;
    PFN_vkDeviceWaitIdle pfn_dev_wait_idle;
    PFN_vkCreateBuffer pfn_create_buf;
    PFN_vkDestroyBuffer pfn_destroy_buf;
    PFN_vkGetBufferMemoryRequirements pfn_get_buf_reqs;
    PFN_vkAllocateMemory pfn_alloc_mem;
    PFN_vkFreeMemory pfn_free_mem;
    PFN_vkBindBufferMemory pfn_bind_buf_mem;
    PFN_vkGetMemoryFdPropertiesKHR pfn_get_fd_props;
    PFN_vkCreateImage pfn_create_img;
    PFN_vkDestroyImage pfn_destroy_img;
    PFN_vkGetImageMemoryRequirements pfn_get_img_reqs;
    PFN_vkBindImageMemory pfn_bind_img_mem;
    PFN_vkCreateCommandPool pfn_create_pool;
    PFN_vkDestroyCommandPool pfn_destroy_pool;
    PFN_vkAllocateCommandBuffers pfn_alloc_cmds;
    PFN_vkResetCommandBuffer pfn_reset_cmd;
    PFN_vkBeginCommandBuffer pfn_begin_cmd;
    PFN_vkEndCommandBuffer pfn_end_cmd;
    PFN_vkCmdCopyBuffer pfn_cmd_copy_buf;
    PFN_vkCmdBlitImage pfn_cmd_blit_img;
    PFN_vkCmdPipelineBarrier pfn_cmd_barrier;
    PFN_vkCreateFence pfn_create_fence;
    PFN_vkDestroyFence pfn_destroy_fence;
    PFN_vkResetFences pfn_reset_fences;
    PFN_vkGetFenceStatus pfn_get_fence_status;
    PFN_vkWaitForFences pfn_wait_fences;
    PFN_vkQueueSubmit pfn_queue_submit;

    CachedBuf cache[VK_BLIT_CACHE_SIZE];
    uint64_t lru_clock;

    BlitJob ring[VK_BLIT_RING_SIZE];
    uint64_t next_seq;
    uint32_t next_ring;

    VkBufferCopy *row_copies;
    uint32_t row_copies_cap;
};

static void cache_destroy_images(ShengVkBlit *vb, CachedBuf *e) {
    if (e->y_img) {
        vb->pfn_destroy_img(vb->dev, e->y_img, NULL);
        e->y_img = VK_NULL_HANDLE;
    }
    if (e->uv_img) {
        vb->pfn_destroy_img(vb->dev, e->uv_img, NULL);
        e->uv_img = VK_NULL_HANDLE;
    }
    e->img_w = e->img_h = e->img_stride = e->img_uv_off = 0;
}

static void cache_free_entry(ShengVkBlit *vb, CachedBuf *e) {
    if (!e->in_use) return;
    cache_destroy_images(vb, e);
    if (e->buf) vb->pfn_destroy_buf(vb->dev, e->buf, NULL);
    if (e->mem) vb->pfn_free_mem(vb->dev, e->mem, NULL);
    memset(e, 0, sizeof(*e));
}

static void complete_job(ShengVkBlit *vb, BlitJob *j) {
    if (!j->active) return;
    vk_blit_done_cb_t cb = j->done_cb;
    void *user = j->cb_user;
    int slot = j->cap_slot;
    j->active = false;
    j->done_cb = NULL;
    j->cb_user = NULL;
    j->cap_slot = -1;
    if (cb) cb(user, slot);
}

void sheng_vk_blit_poll(ShengVkBlit *vb) {
    if (!vb) return;
    for (int i = 0; i < VK_BLIT_RING_SIZE; i++) {
        BlitJob *j = &vb->ring[i];
        if (!j->active) continue;
        if (vb->pfn_get_fence_status(vb->dev, j->fence) == VK_SUCCESS) {
            complete_job(vb, j);
        }
    }
}

void sheng_vk_blit_wait_seq(ShengVkBlit *vb, uint64_t target_seq) {
    if (!vb || target_seq == 0) return;
    for (int i = 0; i < VK_BLIT_RING_SIZE; i++) {
        BlitJob *j = &vb->ring[i];
        if (!j->active) continue;
        if (j->seq <= target_seq) {
            if (vb->pfn_get_fence_status(vb->dev, j->fence) != VK_SUCCESS) {
                vb->pfn_wait_fences(vb->dev, 1, &j->fence, VK_TRUE, 2000000000ULL);
            }
            complete_job(vb, j);
        }
    }
}

void sheng_vk_blit_drain_user(ShengVkBlit *vb, void *user) {
    if (!vb) return;
    for (int i = 0; i < VK_BLIT_RING_SIZE; i++) {
        BlitJob *j = &vb->ring[i];
        if (!j->active) continue;
        if (!user || j->cb_user == user) {
            if (vb->pfn_get_fence_status(vb->dev, j->fence) != VK_SUCCESS) {
                vb->pfn_wait_fences(vb->dev, 1, &j->fence, VK_TRUE, 2000000000ULL);
            }
            complete_job(vb, j);
        }
    }
}

void sheng_vk_blit_evict_ino(ShengVkBlit *vb, uint64_t ino) {
    if (!vb || ino == 0) return;
    for (int i = 0; i < VK_BLIT_CACHE_SIZE; i++) {
        if (vb->cache[i].in_use && vb->cache[i].ino == ino) {
            /* Drain in-flight GPU work before destroying a referenced VkBuffer/VkDeviceMemory */
            sheng_vk_blit_wait_seq(vb, UINT64_MAX);
            cache_free_entry(vb, &vb->cache[i]);
            return;
        }
    }
}

static CachedBuf *cache_get_or_import(ShengVkBlit *vb, int dmabuf_fd, uint64_t ino, uint32_t size) {
    if (!vb || dmabuf_fd < 0 || ino == 0 || size == 0) return NULL;
    for (int i = 0; i < VK_BLIT_CACHE_SIZE; i++) {
        if (vb->cache[i].in_use && vb->cache[i].ino == ino) {
            if (vb->cache[i].size == size) {
                vb->cache[i].last_used = ++vb->lru_clock;
                return &vb->cache[i];
            }
            sheng_vk_blit_wait_seq(vb, UINT64_MAX);
            cache_free_entry(vb, &vb->cache[i]);
            break;
        }
    }

    int slot = -1;
    uint64_t oldest = UINT64_MAX;
    int oldest_idx = 0;
    for (int i = 0; i < VK_BLIT_CACHE_SIZE; i++) {
        if (!vb->cache[i].in_use) {
            slot = i;
            break;
        }
        if (vb->cache[i].last_used < oldest) {
            oldest = vb->cache[i].last_used;
            oldest_idx = i;
        }
    }
    if (slot < 0) {
        sheng_vk_blit_wait_seq(vb, UINT64_MAX);
        cache_free_entry(vb, &vb->cache[oldest_idx]);
        slot = oldest_idx;
    }

    VkExternalMemoryBufferCreateInfo ext_bi;
    memset(&ext_bi, 0, sizeof(ext_bi));
    ext_bi.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO;
    ext_bi.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;

    VkBufferCreateInfo bi;
    memset(&bi, 0, sizeof(bi));
    bi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bi.pNext = &ext_bi;
    bi.size = size;
    bi.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

    VkBuffer buf = VK_NULL_HANDLE;
    if (vb->pfn_create_buf(vb->dev, &bi, NULL, &buf) != VK_SUCCESS) {
        return NULL;
    }

    VkMemoryRequirements req;
    vb->pfn_get_buf_reqs(vb->dev, buf, &req);

    VkMemoryFdPropertiesKHR fp;
    memset(&fp, 0, sizeof(fp));
    fp.sType = VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR;
    if (vb->pfn_get_fd_props(vb->dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, dmabuf_fd, &fp) != VK_SUCCESS) {
        vb->pfn_destroy_buf(vb->dev, buf, NULL);
        return NULL;
    }

    uint32_t mask = req.memoryTypeBits & fp.memoryTypeBits;
    uint32_t mtype = UINT32_MAX;
    for (uint32_t i = 0; i < vb->mem_props.memoryTypeCount; i++) {
        if (mask & (1u << i)) {
            mtype = i;
            break;
        }
    }
    if (mtype == UINT32_MAX) {
        vb->pfn_destroy_buf(vb->dev, buf, NULL);
        return NULL;
    }

    int dup_fd = fcntl(dmabuf_fd, F_DUPFD_CLOEXEC, 0);
    if (dup_fd < 0) {
        vb->pfn_destroy_buf(vb->dev, buf, NULL);
        return NULL;
    }

    VkImportMemoryFdInfoKHR imp;
    memset(&imp, 0, sizeof(imp));
    imp.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR;
    imp.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    imp.fd = dup_fd;

    VkMemoryAllocateInfo ai;
    memset(&ai, 0, sizeof(ai));
    ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    ai.pNext = &imp;
    ai.allocationSize = req.size > size ? req.size : size;
    ai.memoryTypeIndex = mtype;

    VkDeviceMemory mem = VK_NULL_HANDLE;
    if (vb->pfn_alloc_mem(vb->dev, &ai, NULL, &mem) != VK_SUCCESS) {
        close(dup_fd);
        vb->pfn_destroy_buf(vb->dev, buf, NULL);
        return NULL;
    }
    /* Vulkan takes ownership of dup_fd on successful vkAllocateMemory */

    if (vb->pfn_bind_buf_mem(vb->dev, buf, mem, 0) != VK_SUCCESS) {
        vb->pfn_free_mem(vb->dev, mem, NULL);
        vb->pfn_destroy_buf(vb->dev, buf, NULL);
        return NULL;
    }

    CachedBuf *e = &vb->cache[slot];
    memset(e, 0, sizeof(*e));
    e->in_use = true;
    e->ino = ino;
    e->size = size;
    e->buf = buf;
    e->mem = mem;
    e->last_used = ++vb->lru_clock;
    return e;
}

static bool ensure_plane_images(ShengVkBlit *vb, CachedBuf *e,
                                uint32_t w, uint32_t h, uint32_t stride, uint32_t uv_off,
                                bool is_p010) {
    if (!vb->has_drm_mod || !vb->p010_blit_supported) return false;
    if (e->y_img && e->uv_img && e->img_w == w && e->img_h == h &&
        e->img_stride == stride && e->img_uv_off == uv_off && e->img_is_p010 == is_p010) {
        return true;
    }
    if (e->y_img || e->uv_img) {
        sheng_vk_blit_wait_seq(vb, UINT64_MAX);
        cache_destroy_images(vb, e);
    }

    VkFormat y_fmt = is_p010 ? VK_FORMAT_R16_UNORM : VK_FORMAT_R8_UNORM;
    VkFormat uv_fmt = is_p010 ? VK_FORMAT_R16G16_UNORM : VK_FORMAT_R8G8_UNORM;
    VkImageUsageFlags usage = is_p010 ? VK_IMAGE_USAGE_TRANSFER_SRC_BIT : VK_IMAGE_USAGE_TRANSFER_DST_BIT;

    VkExternalMemoryImageCreateInfo ext_ii;
    memset(&ext_ii, 0, sizeof(ext_ii));
    ext_ii.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
    ext_ii.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;

    VkSubresourceLayout y_lay;
    memset(&y_lay, 0, sizeof(y_lay));
    y_lay.offset = 0;
    y_lay.rowPitch = stride;

    VkImageDrmFormatModifierExplicitCreateInfoEXT y_mod;
    memset(&y_mod, 0, sizeof(y_mod));
    y_mod.sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT;
    y_mod.pNext = &ext_ii;
    y_mod.drmFormatModifier = DRM_FORMAT_MOD_LINEAR;
    y_mod.drmFormatModifierPlaneCount = 1;
    y_mod.pPlaneLayouts = &y_lay;

    VkImageCreateInfo yi;
    memset(&yi, 0, sizeof(yi));
    yi.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    yi.pNext = &y_mod;
    yi.imageType = VK_IMAGE_TYPE_2D;
    yi.format = y_fmt;
    yi.extent = (VkExtent3D){ w, h, 1 };
    yi.mipLevels = 1;
    yi.arrayLayers = 1;
    yi.samples = VK_SAMPLE_COUNT_1_BIT;
    yi.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
    yi.usage = usage;
    yi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    yi.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

    VkImage y_img = VK_NULL_HANDLE;
    if (vb->pfn_create_img(vb->dev, &yi, NULL, &y_img) != VK_SUCCESS) {
        return false;
    }
    VkMemoryRequirements y_req;
    vb->pfn_get_img_reqs(vb->dev, y_img, &y_req);
    if (y_req.size > e->size || vb->pfn_bind_img_mem(vb->dev, y_img, e->mem, 0) != VK_SUCCESS) {
        vb->pfn_destroy_img(vb->dev, y_img, NULL);
        return false;
    }

    uint32_t uvw = (w + 1u) / 2u;
    uint32_t uvh = (h + 1u) / 2u;
    VkSubresourceLayout uv_lay;
    memset(&uv_lay, 0, sizeof(uv_lay));
    uv_lay.offset = uv_off;
    uv_lay.rowPitch = stride;

    VkImageDrmFormatModifierExplicitCreateInfoEXT uv_mod;
    memset(&uv_mod, 0, sizeof(uv_mod));
    uv_mod.sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT;
    uv_mod.pNext = &ext_ii;
    uv_mod.drmFormatModifier = DRM_FORMAT_MOD_LINEAR;
    uv_mod.drmFormatModifierPlaneCount = 1;
    uv_mod.pPlaneLayouts = &uv_lay;

    VkImageCreateInfo uvi = yi;
    uvi.pNext = &uv_mod;
    uvi.format = uv_fmt;
    uvi.extent = (VkExtent3D){ uvw, uvh, 1 };

    VkImage uv_img = VK_NULL_HANDLE;
    if (vb->pfn_create_img(vb->dev, &uvi, NULL, &uv_img) != VK_SUCCESS) {
        vb->pfn_destroy_img(vb->dev, y_img, NULL);
        return false;
    }
    VkMemoryRequirements uv_req;
    vb->pfn_get_img_reqs(vb->dev, uv_img, &uv_req);
    if (uv_req.size > e->size ||
        vb->pfn_bind_img_mem(vb->dev, uv_img, e->mem, 0) != VK_SUCCESS) {
        vb->pfn_destroy_img(vb->dev, uv_img, NULL);
        vb->pfn_destroy_img(vb->dev, y_img, NULL);
        return false;
    }

    e->y_img = y_img;
    e->uv_img = uv_img;
    e->img_w = w;
    e->img_h = h;
    e->img_stride = stride;
    e->img_uv_off = uv_off;
    e->img_is_p010 = is_p010;
    return true;
}

static BlitJob *acquire_ring_job(ShengVkBlit *vb) {
    sheng_vk_blit_poll(vb);
    uint32_t idx = vb->next_ring;
    vb->next_ring = (vb->next_ring + 1u) % VK_BLIT_RING_SIZE;
    BlitJob *j = &vb->ring[idx];
    if (j->active) {
        vb->pfn_wait_fences(vb->dev, 1, &j->fence, VK_TRUE, 2000000000ULL);
        complete_job(vb, j);
    }
    vb->pfn_reset_fences(vb->dev, 1, &j->fence);
    vb->pfn_reset_cmd(j->cmd, 0);
    return j;
}

bool sheng_vk_blit_copy(ShengVkBlit *vb,
                        int src_fd, uint64_t src_ino, uint32_t src_size,
                        uint32_t src_stride, uint32_t src_uv_off,
                        int dst_fd, uint64_t dst_ino, uint32_t dst_size,
                        uint32_t dst_stride, uint32_t dst_uv_off,
                        uint32_t width, uint32_t height, uint32_t bpp,
                        vk_blit_done_cb_t done_cb, void *cb_user, int cap_slot,
                        uint64_t *out_seq) {
    if (!vb) return false;
    CachedBuf *sb = cache_get_or_import(vb, src_fd, src_ino, src_size);
    CachedBuf *db = cache_get_or_import(vb, dst_fd, dst_ino, dst_size);
    if (!sb || !db) return false;

    BlitJob *j = acquire_ring_job(vb);
    VkCommandBufferBeginInfo cbi;
    memset(&cbi, 0, sizeof(cbi));
    cbi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    cbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (vb->pfn_begin_cmd(j->cmd, &cbi) != VK_SUCCESS) return false;

    if (src_stride == dst_stride && src_uv_off == dst_uv_off && dst_size >= src_size) {
        VkBufferCopy reg = { 0, 0, src_size };
        vb->pfn_cmd_copy_buf(j->cmd, sb->buf, db->buf, 1, &reg);
    } else if (src_stride == dst_stride) {
        /* Same row pitch, different UV plane offset -> just 2 contiguous DMA copies! */
        uint32_t y_bytes = src_stride * height;
        uint32_t uv_bytes = src_stride * ((height + 1u) / 2u);
        if (y_bytes > src_uv_off) y_bytes = src_uv_off;
        if (y_bytes > dst_uv_off) y_bytes = dst_uv_off;
        if (src_uv_off + uv_bytes > src_size) uv_bytes = src_size - src_uv_off;
        if (dst_uv_off + uv_bytes > dst_size) uv_bytes = dst_size - dst_uv_off;
        VkBufferCopy regs[2];
        uint32_t cnt = 0;
        if (y_bytes > 0) regs[cnt++] = (VkBufferCopy){ 0, 0, y_bytes };
        if (uv_bytes > 0) regs[cnt++] = (VkBufferCopy){ src_uv_off, dst_uv_off, uv_bytes };
        if (cnt == 0) {
            vb->pfn_end_cmd(j->cmd);
            return false;
        }
        vb->pfn_cmd_copy_buf(j->cmd, sb->buf, db->buf, cnt, regs);
    } else {
        uint32_t cw = width * bpp;
        if (cw > src_stride) cw = src_stride;
        if (cw > dst_stride) cw = dst_stride;
        uint32_t uvh = (height + 1u) / 2u;
        uint32_t need = height + uvh;
        if (need > vb->row_copies_cap) {
            VkBufferCopy *nc = (VkBufferCopy *)realloc(vb->row_copies, need * sizeof(VkBufferCopy));
            if (!nc) {
                vb->pfn_end_cmd(j->cmd);
                return false;
            }
            vb->row_copies = nc;
            vb->row_copies_cap = need;
        }
        uint32_t cnt = 0;
        for (uint32_t r = 0; r < height; r++) {
            VkDeviceSize so = (VkDeviceSize)r * src_stride;
            VkDeviceSize dof = (VkDeviceSize)r * dst_stride;
            if (so + cw <= src_size && dof + cw <= dst_size) {
                vb->row_copies[cnt++] = (VkBufferCopy){ so, dof, cw };
            }
        }
        for (uint32_t r = 0; r < uvh; r++) {
            VkDeviceSize so = (VkDeviceSize)src_uv_off + (VkDeviceSize)r * src_stride;
            VkDeviceSize dof = (VkDeviceSize)dst_uv_off + (VkDeviceSize)r * dst_stride;
            if (so + cw <= src_size && dof + cw <= dst_size) {
                vb->row_copies[cnt++] = (VkBufferCopy){ so, dof, cw };
            }
        }
        if (cnt == 0) {
            vb->pfn_end_cmd(j->cmd);
            return false;
        }
        vb->pfn_cmd_copy_buf(j->cmd, sb->buf, db->buf, cnt, vb->row_copies);
    }

    if (vb->pfn_end_cmd(j->cmd) != VK_SUCCESS) return false;

    VkSubmitInfo si;
    memset(&si, 0, sizeof(si));
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &j->cmd;
    if (vb->pfn_queue_submit(vb->queue, 1, &si, j->fence) != VK_SUCCESS) {
        return false;
    }

    j->active = true;
    j->seq = ++vb->next_seq;
    j->done_cb = done_cb;
    j->cb_user = cb_user;
    j->cap_slot = cap_slot;
    if (out_seq) *out_seq = j->seq;
    return true;
}

bool sheng_vk_blit_p010_to_nv12(ShengVkBlit *vb,
                                int src_fd, uint64_t src_ino, uint32_t src_size,
                                uint32_t src_stride, uint32_t src_uv_off,
                                int dst_fd, uint64_t dst_ino, uint32_t dst_size,
                                uint32_t dst_stride, uint32_t dst_uv_off,
                                uint32_t width, uint32_t height,
                                vk_blit_done_cb_t done_cb, void *cb_user, int cap_slot,
                                uint64_t *out_seq) {
    if (!vb || !vb->p010_blit_supported) return false;
    CachedBuf *sb = cache_get_or_import(vb, src_fd, src_ino, src_size);
    CachedBuf *db = cache_get_or_import(vb, dst_fd, dst_ino, dst_size);
    if (!sb || !db) return false;

    if (!ensure_plane_images(vb, sb, width, height, src_stride, src_uv_off, true) ||
        !ensure_plane_images(vb, db, width, height, dst_stride, dst_uv_off, false)) {
        return false;
    }

    BlitJob *j = acquire_ring_job(vb);
    VkCommandBufferBeginInfo cbi;
    memset(&cbi, 0, sizeof(cbi));
    cbi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    cbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (vb->pfn_begin_cmd(j->cmd, &cbi) != VK_SUCCESS) return false;

    VkImageMemoryBarrier pre[4];
    memset(pre, 0, sizeof(pre));
    VkImage imgs[4] = { sb->y_img, sb->uv_img, db->y_img, db->uv_img };
    for (int i = 0; i < 4; i++) {
        pre[i].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        pre[i].srcAccessMask = (i < 2) ? VK_ACCESS_MEMORY_WRITE_BIT : 0;
        pre[i].dstAccessMask = (i < 2) ? VK_ACCESS_TRANSFER_READ_BIT : VK_ACCESS_TRANSFER_WRITE_BIT;
        pre[i].oldLayout = (i < 2) ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_UNDEFINED;
        pre[i].newLayout = (i < 2) ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        pre[i].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        pre[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        pre[i].image = imgs[i];
        pre[i].subresourceRange = (VkImageSubresourceRange){ VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    }
    vb->pfn_cmd_barrier(j->cmd,
                        VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                        0, 0, NULL, 0, NULL, 4, pre);

    VkImageBlit y_blit;
    memset(&y_blit, 0, sizeof(y_blit));
    y_blit.srcSubresource = (VkImageSubresourceLayers){ VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
    y_blit.srcOffsets[1] = (VkOffset3D){ (int32_t)width, (int32_t)height, 1 };
    y_blit.dstSubresource = y_blit.srcSubresource;
    y_blit.dstOffsets[1] = y_blit.srcOffsets[1];
    vb->pfn_cmd_blit_img(j->cmd,
                         sb->y_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                         db->y_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                         1, &y_blit, VK_FILTER_NEAREST);

    uint32_t uvw = (width + 1u) / 2u;
    uint32_t uvh = (height + 1u) / 2u;
    VkImageBlit uv_blit = y_blit;
    uv_blit.srcOffsets[1] = (VkOffset3D){ (int32_t)uvw, (int32_t)uvh, 1 };
    uv_blit.dstOffsets[1] = uv_blit.srcOffsets[1];
    vb->pfn_cmd_blit_img(j->cmd,
                         sb->uv_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                         db->uv_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                         1, &uv_blit, VK_FILTER_NEAREST);

    VkImageMemoryBarrier post[2];
    memset(post, 0, sizeof(post));
    for (int i = 0; i < 2; i++) {
        post[i].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        post[i].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        post[i].dstAccessMask = VK_ACCESS_MEMORY_READ_BIT;
        post[i].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        post[i].newLayout = VK_IMAGE_LAYOUT_GENERAL;
        post[i].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        post[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        post[i].image = (i == 0) ? db->y_img : db->uv_img;
        post[i].subresourceRange = (VkImageSubresourceRange){ VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    }
    vb->pfn_cmd_barrier(j->cmd,
                        VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                        0, 0, NULL, 0, NULL, 2, post);

    if (vb->pfn_end_cmd(j->cmd) != VK_SUCCESS) return false;

    VkSubmitInfo si;
    memset(&si, 0, sizeof(si));
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &j->cmd;
    if (vb->pfn_queue_submit(vb->queue, 1, &si, j->fence) != VK_SUCCESS) {
        return false;
    }

    j->active = true;
    j->seq = ++vb->next_seq;
    j->done_cb = done_cb;
    j->cb_user = cb_user;
    j->cap_slot = cap_slot;
    if (out_seq) *out_seq = j->seq;
    return true;
}

ShengVkBlit *sheng_vk_blit_create(void) {
    const char *cpu_env = getenv("SHENG_VA_CPU_COPY");
    if (cpu_env && cpu_env[0] == '1') {
        return NULL;
    }

    ShengVkBlit *vb = (ShengVkBlit *)calloc(1, sizeof(*vb));
    if (!vb) return NULL;

    vb->vk_lib = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!vb->vk_lib) {
        free(vb);
        return NULL;
    }

    vb->pfn_gipa = (PFN_vkGetInstanceProcAddr)dlsym(vb->vk_lib, "vkGetInstanceProcAddr");
    if (!vb->pfn_gipa) goto fail;

    PFN_vkCreateInstance pfn_create_inst = (PFN_vkCreateInstance)vb->pfn_gipa(VK_NULL_HANDLE, "vkCreateInstance");
    if (!pfn_create_inst) goto fail;

    VkApplicationInfo app;
    memset(&app, 0, sizeof(app));
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.pApplicationName = "sheng_vaapi_blit";
    app.apiVersion = VK_API_VERSION_1_1;

    VkInstanceCreateInfo ici;
    memset(&ici, 0, sizeof(ici));
    ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ici.pApplicationInfo = &app;

    if (pfn_create_inst(&ici, NULL, &vb->instance) != VK_SUCCESS) goto fail;

    vb->pfn_destroy_inst = (PFN_vkDestroyInstance)vb->pfn_gipa(vb->instance, "vkDestroyInstance");
    PFN_vkEnumeratePhysicalDevices pfn_enum_pd =
        (PFN_vkEnumeratePhysicalDevices)vb->pfn_gipa(vb->instance, "vkEnumeratePhysicalDevices");
    PFN_vkGetPhysicalDeviceProperties pfn_pd_props =
        (PFN_vkGetPhysicalDeviceProperties)vb->pfn_gipa(vb->instance, "vkGetPhysicalDeviceProperties");
    PFN_vkGetPhysicalDeviceMemoryProperties pfn_pd_mem =
        (PFN_vkGetPhysicalDeviceMemoryProperties)vb->pfn_gipa(vb->instance, "vkGetPhysicalDeviceMemoryProperties");
    PFN_vkGetPhysicalDeviceQueueFamilyProperties pfn_pd_qf =
        (PFN_vkGetPhysicalDeviceQueueFamilyProperties)vb->pfn_gipa(vb->instance, "vkGetPhysicalDeviceQueueFamilyProperties");
    PFN_vkEnumerateDeviceExtensionProperties pfn_enum_ext =
        (PFN_vkEnumerateDeviceExtensionProperties)vb->pfn_gipa(vb->instance, "vkEnumerateDeviceExtensionProperties");
    PFN_vkGetPhysicalDeviceFormatProperties2 pfn_fmt_props2 =
        (PFN_vkGetPhysicalDeviceFormatProperties2)vb->pfn_gipa(vb->instance, "vkGetPhysicalDeviceFormatProperties2");
    PFN_vkCreateDevice pfn_create_dev =
        (PFN_vkCreateDevice)vb->pfn_gipa(vb->instance, "vkCreateDevice");
    vb->pfn_gdpa = (PFN_vkGetDeviceProcAddr)vb->pfn_gipa(vb->instance, "vkGetDeviceProcAddr");

    if (!pfn_enum_pd || !pfn_pd_props || !pfn_pd_mem || !pfn_pd_qf || !pfn_enum_ext || !pfn_create_dev || !vb->pfn_gdpa) {
        goto fail;
    }

    uint32_t pd_cnt = 8;
    VkPhysicalDevice pds[8];
    if (pfn_enum_pd(vb->instance, &pd_cnt, pds) != VK_SUCCESS || pd_cnt == 0) goto fail;

    /* Pick first non-CPU GPU (Turnip Adreno 740) */
    vb->phys = VK_NULL_HANDLE;
    for (uint32_t i = 0; i < pd_cnt; i++) {
        VkPhysicalDeviceProperties props;
        pfn_pd_props(pds[i], &props);
        if (props.deviceType != VK_PHYSICAL_DEVICE_TYPE_CPU) {
            vb->phys = pds[i];
            break;
        }
    }
    if (!vb->phys) goto fail;

    pfn_pd_mem(vb->phys, &vb->mem_props);

    uint32_t qf_cnt = 8;
    VkQueueFamilyProperties qfs[8];
    pfn_pd_qf(vb->phys, &qf_cnt, qfs);
    vb->queue_family = UINT32_MAX;
    for (uint32_t i = 0; i < qf_cnt; i++) {
        if (qfs[i].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_TRANSFER_BIT)) {
            vb->queue_family = i;
            if (qfs[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) break;
        }
    }
    if (vb->queue_family == UINT32_MAX) goto fail;

    uint32_t ext_cnt = 0;
    pfn_enum_ext(vb->phys, NULL, &ext_cnt, NULL);
    bool has_ext_fd = false, has_ext_dma = false, has_drm_mod = false;
    if (ext_cnt > 0) {
        VkExtensionProperties *exts = (VkExtensionProperties *)calloc(ext_cnt, sizeof(*exts));
        if (exts) {
            pfn_enum_ext(vb->phys, NULL, &ext_cnt, exts);
            for (uint32_t i = 0; i < ext_cnt; i++) {
                if (strcmp(exts[i].extensionName, "VK_KHR_external_memory_fd") == 0) has_ext_fd = true;
                else if (strcmp(exts[i].extensionName, "VK_EXT_external_memory_dma_buf") == 0) has_ext_dma = true;
                else if (strcmp(exts[i].extensionName, "VK_EXT_image_drm_format_modifier") == 0) has_drm_mod = true;
            }
            free(exts);
        }
    }
    if (!has_ext_fd || !has_ext_dma) goto fail;
    vb->has_drm_mod = has_drm_mod;

    /* Check if linear R16/R16G16 BLIT_SRC and R8/R8G8 BLIT_DST are supported for GPU P010->NV12 */
    if (has_drm_mod && pfn_fmt_props2) {
        VkFormat fmts[4] = { VK_FORMAT_R16_UNORM, VK_FORMAT_R16G16_UNORM, VK_FORMAT_R8_UNORM, VK_FORMAT_R8G8_UNORM };
        VkFormatFeatureFlags need[4] = {
            VK_FORMAT_FEATURE_BLIT_SRC_BIT, VK_FORMAT_FEATURE_BLIT_SRC_BIT,
            VK_FORMAT_FEATURE_BLIT_DST_BIT, VK_FORMAT_FEATURE_BLIT_DST_BIT
        };
        bool ok_all = true;
        for (int f = 0; f < 4; f++) {
            VkDrmFormatModifierPropertiesEXT mods[16];
            VkDrmFormatModifierPropertiesListEXT ml;
            memset(&ml, 0, sizeof(ml));
            ml.sType = VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT;
            ml.drmFormatModifierCount = 16;
            ml.pDrmFormatModifierProperties = mods;
            VkFormatProperties2 fp2;
            memset(&fp2, 0, sizeof(fp2));
            fp2.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2;
            fp2.pNext = &ml;
            pfn_fmt_props2(vb->phys, fmts[f], &fp2);
            bool found_lin = false;
            for (uint32_t m = 0; m < ml.drmFormatModifierCount && m < 16; m++) {
                if (mods[m].drmFormatModifier == DRM_FORMAT_MOD_LINEAR &&
                    (mods[m].drmFormatModifierTilingFeatures & need[f]) == need[f]) {
                    found_lin = true;
                    break;
                }
            }
            if (!found_lin) { ok_all = false; break; }
        }
        vb->p010_blit_supported = ok_all;
    }

    const char *req_exts[3];
    uint32_t req_cnt = 0;
    req_exts[req_cnt++] = "VK_KHR_external_memory_fd";
    req_exts[req_cnt++] = "VK_EXT_external_memory_dma_buf";
    if (has_drm_mod) req_exts[req_cnt++] = "VK_EXT_image_drm_format_modifier";

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci;
    memset(&qci, 0, sizeof(qci));
    qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    qci.queueFamilyIndex = vb->queue_family;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;

    VkDeviceCreateInfo dci;
    memset(&dci, 0, sizeof(dci));
    dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = req_cnt;
    dci.ppEnabledExtensionNames = req_exts;

    if (pfn_create_dev(vb->phys, &dci, NULL, &vb->dev) != VK_SUCCESS) goto fail;

#define LOAD_DEV_FN(field, name) do { \
    vb->field = (typeof(vb->field))vb->pfn_gdpa(vb->dev, #name); \
    if (!vb->field) goto fail; \
} while (0)

    PFN_vkGetDeviceQueue pfn_get_queue = (PFN_vkGetDeviceQueue)vb->pfn_gdpa(vb->dev, "vkGetDeviceQueue");
    if (!pfn_get_queue) goto fail;
    pfn_get_queue(vb->dev, vb->queue_family, 0, &vb->queue);

    LOAD_DEV_FN(pfn_destroy_dev, vkDestroyDevice);
    LOAD_DEV_FN(pfn_dev_wait_idle, vkDeviceWaitIdle);
    LOAD_DEV_FN(pfn_create_buf, vkCreateBuffer);
    LOAD_DEV_FN(pfn_destroy_buf, vkDestroyBuffer);
    LOAD_DEV_FN(pfn_get_buf_reqs, vkGetBufferMemoryRequirements);
    LOAD_DEV_FN(pfn_alloc_mem, vkAllocateMemory);
    LOAD_DEV_FN(pfn_free_mem, vkFreeMemory);
    LOAD_DEV_FN(pfn_bind_buf_mem, vkBindBufferMemory);
    LOAD_DEV_FN(pfn_get_fd_props, vkGetMemoryFdPropertiesKHR);
    LOAD_DEV_FN(pfn_create_img, vkCreateImage);
    LOAD_DEV_FN(pfn_destroy_img, vkDestroyImage);
    LOAD_DEV_FN(pfn_get_img_reqs, vkGetImageMemoryRequirements);
    LOAD_DEV_FN(pfn_bind_img_mem, vkBindImageMemory);
    LOAD_DEV_FN(pfn_create_pool, vkCreateCommandPool);
    LOAD_DEV_FN(pfn_destroy_pool, vkDestroyCommandPool);
    LOAD_DEV_FN(pfn_alloc_cmds, vkAllocateCommandBuffers);
    LOAD_DEV_FN(pfn_reset_cmd, vkResetCommandBuffer);
    LOAD_DEV_FN(pfn_begin_cmd, vkBeginCommandBuffer);
    LOAD_DEV_FN(pfn_end_cmd, vkEndCommandBuffer);
    LOAD_DEV_FN(pfn_cmd_copy_buf, vkCmdCopyBuffer);
    LOAD_DEV_FN(pfn_cmd_blit_img, vkCmdBlitImage);
    LOAD_DEV_FN(pfn_cmd_barrier, vkCmdPipelineBarrier);
    LOAD_DEV_FN(pfn_create_fence, vkCreateFence);
    LOAD_DEV_FN(pfn_destroy_fence, vkDestroyFence);
    LOAD_DEV_FN(pfn_reset_fences, vkResetFences);
    LOAD_DEV_FN(pfn_get_fence_status, vkGetFenceStatus);
    LOAD_DEV_FN(pfn_wait_fences, vkWaitForFences);
    LOAD_DEV_FN(pfn_queue_submit, vkQueueSubmit);
#undef LOAD_DEV_FN

    VkCommandPoolCreateInfo pci;
    memset(&pci, 0, sizeof(pci));
    pci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    pci.queueFamilyIndex = vb->queue_family;
    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    if (vb->pfn_create_pool(vb->dev, &pci, NULL, &vb->pool) != VK_SUCCESS) goto fail;

    VkCommandBuffer cmds[VK_BLIT_RING_SIZE];
    VkCommandBufferAllocateInfo cbai;
    memset(&cbai, 0, sizeof(cbai));
    cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cbai.commandPool = vb->pool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = VK_BLIT_RING_SIZE;
    if (vb->pfn_alloc_cmds(vb->dev, &cbai, cmds) != VK_SUCCESS) goto fail;

    VkFenceCreateInfo fci;
    memset(&fci, 0, sizeof(fci));
    fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    for (int i = 0; i < VK_BLIT_RING_SIZE; i++) {
        vb->ring[i].cmd = cmds[i];
        vb->ring[i].cap_slot = -1;
        if (vb->pfn_create_fence(vb->dev, &fci, NULL, &vb->ring[i].fence) != VK_SUCCESS) goto fail;
    }

    sheng_va_log("vk_blit ready on Turnip GPU (drm_mod=%d p010_blit=%d)", vb->has_drm_mod, vb->p010_blit_supported);
    return vb;

fail:
    sheng_vk_blit_destroy(vb);
    return NULL;
}

void sheng_vk_blit_destroy(ShengVkBlit *vb) {
    if (!vb) return;
    if (vb->dev && vb->pfn_dev_wait_idle) {
        vb->pfn_dev_wait_idle(vb->dev);
    }
    for (int i = 0; i < VK_BLIT_RING_SIZE; i++) {
        complete_job(vb, &vb->ring[i]);
        if (vb->ring[i].fence && vb->dev && vb->pfn_destroy_fence) {
            vb->pfn_destroy_fence(vb->dev, vb->ring[i].fence, NULL);
        }
    }
    if (vb->dev) {
        for (int i = 0; i < VK_BLIT_CACHE_SIZE; i++) {
            cache_free_entry(vb, &vb->cache[i]);
        }
        if (vb->pool && vb->pfn_destroy_pool) vb->pfn_destroy_pool(vb->dev, vb->pool, NULL);
        if (vb->pfn_destroy_dev) vb->pfn_destroy_dev(vb->dev, NULL);
    }
    if (vb->instance && vb->pfn_destroy_inst) {
        vb->pfn_destroy_inst(vb->instance, NULL);
    }
    free(vb->row_copies);
    if (vb->vk_lib) dlclose(vb->vk_lib);
    free(vb);
}
