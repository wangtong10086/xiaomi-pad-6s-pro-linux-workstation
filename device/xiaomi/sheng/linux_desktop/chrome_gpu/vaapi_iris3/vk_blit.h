#ifndef SHENG_VAAPI_VK_BLIT_H
#define SHENG_VAAPI_VK_BLIT_H

#include <stdbool.h>
#include <stdint.h>

typedef struct ShengVkBlit ShengVkBlit;
typedef void (*vk_blit_done_cb_t)(void *user, int cap_slot);

ShengVkBlit *sheng_vk_blit_create(void);
void sheng_vk_blit_destroy(ShengVkBlit *vb);

/* Poll completed GPU jobs (non-blocking) and invoke done_cb to release V4L2 slots */
void sheng_vk_blit_poll(ShengVkBlit *vb);

/* Wait for all GPU jobs up to target_seq (or UINT64_MAX for all) to complete */
void sheng_vk_blit_wait_seq(ShengVkBlit *vb, uint64_t target_seq);

/* Wait for all GPU jobs referencing user (e.g., an Iris3Dec being torn down) */
void sheng_vk_blit_drain_user(ShengVkBlit *vb, void *user);

/* Evict cached VkBuffer/VkDeviceMemory for a dmabuf inode before closing its fd */
void sheng_vk_blit_evict_ino(ShengVkBlit *vb, uint64_t ino);

/*
 * Async GPU-to-GPU linear DMA-BUF copy (NV12/P010/etc.).
 * Same-layout path uses a single vkCmdCopyBuffer; strided mismatch uses batched row copies.
 * On success returns true, stores monotonic sequence in *out_seq, and invokes done_cb(cb_user, cap_slot)
 * when the GPU fence completes.
 */
bool sheng_vk_blit_copy(ShengVkBlit *vb,
                        int src_fd, uint64_t src_ino, uint32_t src_size,
                        uint32_t src_stride, uint32_t src_uv_off,
                        int dst_fd, uint64_t dst_ino, uint32_t dst_size,
                        uint32_t dst_stride, uint32_t dst_uv_off,
                        uint32_t width, uint32_t height, uint32_t bpp,
                        vk_blit_done_cb_t done_cb, void *cb_user, int cap_slot,
                        uint64_t *out_seq);

/*
 * Async GPU P010 -> NV12 conversion via hardware vkCmdBlitImage (R16_UNORM->R8_UNORM
 * for Y plane, R16G16_UNORM->R8G8_UNORM for UV plane).
 * Returns false if hardware blit is unavailable for this layout (caller falls back to NEON).
 */
bool sheng_vk_blit_p010_to_nv12(ShengVkBlit *vb,
                                int src_fd, uint64_t src_ino, uint32_t src_size,
                                uint32_t src_stride, uint32_t src_uv_off,
                                int dst_fd, uint64_t dst_ino, uint32_t dst_size,
                                uint32_t dst_stride, uint32_t dst_uv_off,
                                uint32_t width, uint32_t height,
                                vk_blit_done_cb_t done_cb, void *cb_user, int cap_slot,
                                uint64_t *out_seq);

#endif /* SHENG_VAAPI_VK_BLIT_H */
