#define _GNU_SOURCE
#include "vaapi_driver.h"

#include <drm/drm_fourcc.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/dma-buf.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef DRM_FORMAT_R16
#define DRM_FORMAT_R16 fourcc_code('R', '1', '6', ' ')
#endif
#ifndef DRM_FORMAT_GR1616
#define DRM_FORMAT_GR1616 fourcc_code('G', 'R', '3', '2')
#endif
#ifndef DRM_FORMAT_P010
#define DRM_FORMAT_P010 fourcc_code('P', '0', '1', '0')
#endif

static int g_dbg = -1;

int sheng_va_debug_enabled(void) {
    if (g_dbg < 0) {
        const char *e = getenv("SHENG_VA_DEBUG");
        g_dbg = (e && e[0] >= '1' && e[0] <= '9') ? (e[0] - '0') : 0;
    }
    return g_dbg;
}

static void sheng_va_trace(const char *fmt, ...) {
    if (sheng_va_debug_enabled() < 2) return;
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "[sheng_va_tr] ");
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    va_end(ap);
}

void sheng_va_log(const char *fmt, ...) {
    if (!sheng_va_debug_enabled()) return;
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "[sheng_vaapi] ");
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    va_end(ap);
}

static const VAProfile kSupportedProfiles[] = {
    VAProfileNone,
    VAProfileH264ConstrainedBaseline,
    VAProfileH264Main,
    VAProfileH264High,
    VAProfileHEVCMain,
    VAProfileHEVCMain10,
    VAProfileVP9Profile0,
    VAProfileVP9Profile2,
    VAProfileAV1Profile0,
};

static bool sheng_export_p010_enabled(void) {
    const char *e = getenv("SHENG_VA_EXPORT_P010");
    return (e && e[0] == '1');
}

static uint32_t rt_format_for_profile(VAProfile p) {
    if (p == VAProfileNone)
        return VA_RT_FORMAT_YUV420 | VA_RT_FORMAT_YUV420_10 | VA_RT_FORMAT_RGB32;
    if (p == VAProfileHEVCMain10 || p == VAProfileVP9Profile2 || p == VAProfileAV1Profile0)
        return VA_RT_FORMAT_YUV420 | VA_RT_FORMAT_YUV420_10;
    return VA_RT_FORMAT_YUV420;
}

static bool is_rgb32_va_fourcc(uint32_t f) {
    return f == VA_FOURCC_BGRA || f == VA_FOURCC_BGRX ||
           f == VA_FOURCC_RGBA || f == VA_FOURCC_RGBX ||
           f == VA_FOURCC_ARGB || f == VA_FOURCC_XRGB ||
           f == VA_FOURCC_ABGR || f == VA_FOURCC_XBGR;
}

static uint32_t va_fourcc_to_drm_format(uint32_t f) {
    switch (f) {
        case VA_FOURCC_ARGB:
        case VA_FOURCC_BGRA: return DRM_FORMAT_ARGB8888;
        case VA_FOURCC_XRGB:
        case VA_FOURCC_BGRX: return DRM_FORMAT_XRGB8888;
        case VA_FOURCC_ABGR:
        case VA_FOURCC_RGBA: return DRM_FORMAT_ABGR8888;
        case VA_FOURCC_XBGR:
        case VA_FOURCC_RGBX: return DRM_FORMAT_XBGR8888;
        case VA_FOURCC_P010: return DRM_FORMAT_P010;
        case VA_FOURCC_I420: return DRM_FORMAT_YUV420;
        case VA_FOURCC_YV12: return DRM_FORMAT_YVU420;
        default:             return DRM_FORMAT_NV12;
    }
}

static uint32_t drm_format_to_va_fourcc(uint32_t df) {
    switch (df) {
        case DRM_FORMAT_ARGB8888: return VA_FOURCC_ARGB;
        case DRM_FORMAT_XRGB8888: return VA_FOURCC_XRGB;
        case DRM_FORMAT_ABGR8888: return VA_FOURCC_ABGR;
        case DRM_FORMAT_XBGR8888: return VA_FOURCC_XBGR;
        case DRM_FORMAT_BGRA8888: return VA_FOURCC_BGRA;
        case DRM_FORMAT_BGRX8888: return VA_FOURCC_BGRX;
        case DRM_FORMAT_RGBA8888: return VA_FOURCC_RGBA;
        case DRM_FORMAT_RGBX8888: return VA_FOURCC_RGBX;
        case DRM_FORMAT_P010:     return VA_FOURCC_P010;
        case DRM_FORMAT_YUV420:   return VA_FOURCC_I420;
        case DRM_FORMAT_YVU420:   return VA_FOURCC_YV12;
        case DRM_FORMAT_NV12:     return VA_FOURCC_NV12;
        default:                  return df;
    }
}

static uint32_t align_up(uint32_t v, uint32_t a) {
    return (v + a - 1u) & ~(a - 1u);
}

ShengBuffer *drv_find_buffer(ShengDriver *drv, VABufferID id) {
    if (!drv || id == VA_INVALID_ID || id == 0 || id >= MAX_BUFFERS) return NULL;
    return drv->buffers[id].in_use ? &drv->buffers[id] : NULL;
}

ShengSurface *drv_find_surface(ShengDriver *drv, VASurfaceID id) {
    if (!drv || id == VA_INVALID_ID || id == 0 || id >= MAX_SURFACES) return NULL;
    return drv->surfaces[id].in_use ? &drv->surfaces[id] : NULL;
}

static ShengConfig *drv_find_config(ShengDriver *drv, VAConfigID id) {
    if (!drv || id == VA_INVALID_ID || id == 0 || id >= MAX_CONFIGS) return NULL;
    return drv->configs[id].in_use ? &drv->configs[id] : NULL;
}

static ShengContext *drv_find_context(ShengDriver *drv, VAContextID id) {
    if (!drv || id == VA_INVALID_ID || id == 0 || id >= MAX_CONTEXTS) return NULL;
    return drv->contexts[id].in_use ? &drv->contexts[id] : NULL;
}

static ShengImage *drv_find_image(ShengDriver *drv, VAImageID id) {
    if (!drv || id == VA_INVALID_ID || id == 0 || id >= MAX_IMAGES) return NULL;
    return drv->images[id].in_use ? &drv->images[id] : NULL;
}

static void surface_release_v4l2_slot(ShengSurface *s) {
    if (!s) return;
    if (s->v4l2_cap_slot >= 0 && s->dec_ctx && s->dec_ctx->dec) {
        iris3_dec_release_slot(s->dec_ctx->dec, s->v4l2_cap_slot);
    }
    if (s->v4l2_cap_slot >= 0) {
        s->v4l2_cap_slot = -1;
        if (!s->dmabuf_owned && !s->imported_ext) {
            s->dmabuf_fd = -1;
            s->dmabuf_ino = 0;
            s->exported = false;
        }
    }
}

static uint64_t fd_get_ino(int fd) {
    if (fd < 0) return 0;
    struct stat st;
    if (fstat(fd, &st) == 0) return (uint64_t)st.st_ino;
    return 0;
}

static void surface_release_dmabuf(ShengDriver *drv, ShengSurface *s) {
    if (!s) return;
    if (s->dec_ctx && s->dec_ctx->dec && s->dmabuf_ino != 0) {
        Iris3Dec *dec = s->dec_ctx->dec;
        for (int t = 0; t < 20 && dec->queued_cap_is_direct &&
                        dec->queued_cap_ino == s->dmabuf_ino; t++) {
            iris3_dec_poll_drain(dec, 5);
        }
    }
    if (drv && s->dmabuf_ino != 0) {
        for (int i = 1; i < MAX_CONTEXTS; i++) {
            if (drv->contexts[i].in_use && drv->contexts[i].dec) {
                iris3_dec_forget_ino(drv->contexts[i].dec, s->dmabuf_ino);
            }
        }
    }
    if (drv && drv->vk_blit) {
        if (s->pending_gpu_seq) {
            sheng_vk_blit_wait_seq(drv->vk_blit, s->pending_gpu_seq);
            s->pending_gpu_seq = 0;
        }
        if ((s->dmabuf_owned || s->imported_ext) && s->dmabuf_ino != 0) {
            sheng_vk_blit_evict_ino(drv->vk_blit, s->dmabuf_ino);
        }
    }
    surface_release_v4l2_slot(s);
    if ((s->dmabuf_owned || s->imported_ext) && s->dmabuf_fd >= 0) {
        close(s->dmabuf_fd);
    }
    s->dmabuf_fd = -1;
    s->dmabuf_ino = 0;
    s->dmabuf_owned = false;
    s->imported_ext = false;
    s->exported = false;
    s->pending_gpu_seq = 0;
}

/* Ensure a surface has a valid CPU/GPU-accessible DMA-BUF (allocating linear NV12/P010/RGB32/I420 if needed) */
static bool surface_ensure_dmabuf(ShengDriver *drv, ShengSurface *s) {
    if (s->dmabuf_fd >= 0) return true;
    uint32_t stride, ah, uv_off, sz;
    if (is_rgb32_va_fourcc(s->fourcc)) {
        stride = align_up(s->width * 4u, 256u);
        ah = align_up(s->height, 16u);
        uv_off = 0;
        sz = stride * ah;
    } else if (s->fourcc == VA_FOURCC_I420 || s->fourcc == VA_FOURCC_YV12) {
        stride = align_up(s->width, 64u);
        ah = align_up(s->height, 16u);
        uv_off = stride * ah;
        sz = uv_off + (stride / 2u) * (ah / 2u) * 2u;
    } else {
        uint32_t bpp = (s->fourcc == VA_FOURCC_P010) ? 2u : 1u;
        stride = align_up(s->width * bpp, 128u);
        ah = align_up(s->height, 32u);
        uv_off = stride * ah;
        sz = uv_off + stride * (ah / 2u);
    }
    sz = align_up(sz, 4096u);
    int fd = sheng_dmabuf_alloc(drv->heap_fd, sz);
    if (fd < 0) return false;
    s->dmabuf_fd = fd;
    s->dmabuf_ino = fd_get_ino(fd);
    s->dmabuf_owned = true;
    s->imported_ext = false;
    s->dmabuf_size = sz;
    s->stride = stride;
    s->aligned_h = ah;
    s->uv_offset = uv_off;
    s->crop_w = s->width;
    s->crop_h = s->height;
    return true;
}

static uint32_t va_fourcc_to_v4l2_pixfmt(uint32_t f) {
    if (f == VA_FOURCC_P010) return V4L2_PIX_FMT_P010;
    if (f == VA_FOURCC_NV12) return V4L2_PIX_FMT_NV12;
    return 0;
}

/* Allocate a DMA-BUF matching the active Iris3 CAPTURE layout when dimensions match */
static bool surface_ensure_dmabuf_for_dec(ShengDriver *drv, ShengSurface *s, Iris3Dec *dec) {
    if (s->dmabuf_fd >= 0) return true;
    if (dec && dec->cap_started && !s->p010_downgraded &&
        !is_rgb32_va_fourcc(s->fourcc) &&
        s->fourcc != VA_FOURCC_I420 && s->fourcc != VA_FOURCC_YV12 &&
        dec->cap_buf_size > 0 && dec->cap_stride > 0 && dec->cap_aligned_h > 0) {
        uint32_t bpp = (dec->cap_fourcc == V4L2_PIX_FMT_P010) ? 2u : 1u;
        bool dims_match = dec->cap_stride >= s->width * bpp &&
                          dec->cap_aligned_h >= s->height &&
                          (dec->cap_crop_w == 0 || dec->cap_crop_w == s->width) &&
                          (dec->cap_crop_h == 0 || dec->cap_crop_h == s->height);
        if (dims_match) {
            uint32_t sz = (uint32_t)dec->cap_buf_size;
            int fd = sheng_dmabuf_alloc(drv->heap_fd, sz);
            if (fd < 0) return false;
            s->dmabuf_fd = fd;
            s->dmabuf_ino = fd_get_ino(fd);
            s->dmabuf_owned = true;
            s->imported_ext = false;
            s->dmabuf_size = sz;
            s->stride = dec->cap_stride;
            s->aligned_h = dec->cap_aligned_h;
            s->uv_offset = dec->cap_stride * dec->cap_aligned_h;
            s->fourcc = (dec->cap_fourcc == V4L2_PIX_FMT_P010) ? VA_FOURCC_P010 : VA_FOURCC_NV12;
            s->crop_w = dec->cap_crop_w ? dec->cap_crop_w : s->width;
            s->crop_h = dec->cap_crop_h ? dec->cap_crop_h : s->height;
            return true;
        }
    }
    return surface_ensure_dmabuf(drv, s);
}

/* Promote a pinned V4L2 capture surface to an owned DMA-BUF so its V4L2 slot can return to Iris3 */
static bool surface_promote_from_v4l2(ShengDriver *drv, ShengSurface *s) {
    if (!s || s->v4l2_cap_slot < 0 || s->dmabuf_fd < 0 || s->dmabuf_size == 0) return false;
    int old_fd = s->dmabuf_fd;
    uint32_t sz = s->dmabuf_size;
    int new_fd = sheng_dmabuf_alloc(drv->heap_fd, sz);
    if (new_fd < 0) return false;

    void *src = mmap(NULL, sz, PROT_READ, MAP_SHARED, old_fd, 0);
    void *dst = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_SHARED, new_fd, 0);
    if (src == MAP_FAILED || dst == MAP_FAILED) {
        if (src != MAP_FAILED) munmap(src, sz);
        if (dst != MAP_FAILED) munmap(dst, sz);
        close(new_fd);
        return false;
    }
    sheng_dmabuf_sync(old_fd, DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ);
    sheng_dmabuf_sync(new_fd, DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE);
    memcpy(dst, src, sz);
    sheng_dmabuf_sync(new_fd, DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE);
    sheng_dmabuf_sync(old_fd, DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ);
    munmap(src, sz);
    munmap(dst, sz);

    surface_release_v4l2_slot(s);
    s->dmabuf_fd = new_fd;
    s->dmabuf_ino = fd_get_ino(new_fd);
    s->dmabuf_owned = true;
    s->imported_ext = false;
    return true;
}

static void on_vk_blit_done(void *user, int cap_slot) {
    Iris3Dec *dec = (Iris3Dec *)user;
    if (dec && cap_slot >= 0) {
        iris3_dec_release_slot(dec, cap_slot);
    }
}

static void on_iris3_cap_evict(void *user, Iris3Dec *dec) {
    ShengDriver *drv = (ShengDriver *)user;
    if (!drv || !drv->vk_blit || !dec) return;
    sheng_vk_blit_drain_user(drv->vk_blit, dec);
    for (uint32_t i = 0; i < dec->cap_count && i < IRIS3_MAX_CAP_BUFS; i++) {
        if (dec->cap_inos[i] != 0) {
            sheng_vk_blit_evict_ino(drv->vk_blit, dec->cap_inos[i]);
        }
    }
}

/* Called by Iris3Dec when a decoded frame completes for surface_id */
static void on_iris3_frame(void *user, uint32_t surface_id, uint32_t seq,
                           int cap_slot, int dmabuf_fd, uint32_t size,
                           uint32_t stride, uint32_t aligned_h,
                           uint32_t crop_w, uint32_t crop_h,
                           uint32_t v4l2_fourcc, uint32_t bytesused) {
    ShengDriver *drv = (ShengDriver *)user;
    if (drv->vk_blit) {
        sheng_vk_blit_poll(drv->vk_blit);
    }
    ShengSurface *s = drv_find_surface(drv, surface_id);
    if (!s) {
        /* Surface was destroyed before decode finished -> release slot immediately */
        if (cap_slot >= 0) {
            for (int i = 1; i < MAX_CONTEXTS; i++) {
                if (drv->contexts[i].in_use && drv->contexts[i].dec) {
                    Iris3Dec *dec = drv->contexts[i].dec;
                    if ((uint32_t)cap_slot < dec->cap_count && dec->cap_fds[cap_slot] == dmabuf_fd) {
                        iris3_dec_release_slot(dec, cap_slot);
                        break;
                    }
                }
            }
        }
        return;
    }

    if (bytesused == 0 || dmabuf_fd < 0 ||
        (cap_slot < 0 && cap_slot != IRIS3_CAP_SLOT_DIRECT_HIT &&
         cap_slot != IRIS3_CAP_SLOT_DIRECT_MISS)) {
        s->decoded_seq = seq;
        s->hidden_done = true;
        return;
    }

    Iris3Dec *dec = (s->dec_ctx && s->dec_ctx->dec) ? s->dec_ctx->dec : NULL;

    /* Fast path: Iris3 VPU decoded directly into s->dmabuf_fd (0 copy, 0 vk_blit!) */
    if (cap_slot == IRIS3_CAP_SLOT_DIRECT_HIT && s->dmabuf_fd >= 0 &&
        (dmabuf_fd == s->dmabuf_fd ||
         (s->dmabuf_ino != 0 && fd_get_ino(dmabuf_fd) == s->dmabuf_ino))) {
        s->v4l2_cap_slot = -1;
        s->crop_w = crop_w ? crop_w : s->width;
        s->crop_h = crop_h ? crop_h : s->height;
        s->decoded_seq = seq;
        s->hidden_done = false;
        return;
    }

    bool is_direct_miss = (cap_slot == IRIS3_CAP_SLOT_DIRECT_MISS ||
                           cap_slot == IRIS3_CAP_SLOT_DIRECT_HIT);
    bool must_copy_in_place = is_direct_miss ||
                              ((s->exported || s->imported_ext) && s->dmabuf_fd >= 0 && s->v4l2_cap_slot < 0) ||
                              (dec && dec->direct_mode);

    /*
     * Copy/convert decoded pixels IN-PLACE into s->dmabuf_fd when:
     *  - surface was exported/imported externally (e.g. P010->NV12 or stride fallback), or
     *  - direct_mode fell back to a scratch slot / reorder miss (never pin scratch slots!).
     * For exported/imported surfaces on scratch slots, offload to Turnip Vulkan vk_blit.
     * On 8-bit NV12 direct hits above, this entire block (and vk_blit init) is bypassed!
     */
    if (must_copy_in_place) {
        if (!s->exported && !s->imported_ext && !s->p010_downgraded &&
            v4l2_fourcc == V4L2_PIX_FMT_P010 && s->fourcc != VA_FOURCC_P010) {
            surface_release_dmabuf(drv, s);
            s->fourcc = VA_FOURCC_P010;
        }
        if (s->dmabuf_fd < 0 && !surface_ensure_dmabuf_for_dec(drv, s, dec)) {
            if (cap_slot >= 0 && dec) iris3_dec_release_slot(dec, cap_slot);
            s->decoded_seq = seq;
            return;
        }

        uint32_t src_uv_off = stride * aligned_h;
        if (!is_direct_miss && cap_slot >= 0 && (s->exported || s->imported_ext)) {
            uint64_t src_ino = (dec && (uint32_t)cap_slot < dec->cap_count && dec->cap_inos[cap_slot])
                ? dec->cap_inos[cap_slot]
                : fd_get_ino(dmabuf_fd);
            if (s->dmabuf_ino == 0) s->dmabuf_ino = fd_get_ino(s->dmabuf_fd);

            if (!drv->vk_blit && !drv->vk_blit_tried) {
                drv->vk_blit_tried = true;
                drv->vk_blit = sheng_vk_blit_create();
            }

            bool gpu_done = false;
            if (drv->vk_blit && dec) {
                uint64_t gseq = 0;
                uint32_t cw = crop_w ? crop_w : s->width;
                uint32_t ch = crop_h ? crop_h : s->height;
                if (cw > s->width) cw = s->width;
                if (ch > s->height) ch = s->height;

                if (v4l2_fourcc == V4L2_PIX_FMT_P010 && s->fourcc == VA_FOURCC_NV12) {
                    if (cw > s->stride) cw = s->stride;
                    if (cw * 2u > stride) cw = stride / 2u;
                    gpu_done = sheng_vk_blit_p010_to_nv12(
                        drv->vk_blit,
                        dmabuf_fd, src_ino, size, stride, src_uv_off,
                        s->dmabuf_fd, s->dmabuf_ino, s->dmabuf_size, s->stride, s->uv_offset,
                        cw, ch, on_vk_blit_done, dec, cap_slot, &gseq);
                } else {
                    uint32_t bpp = (v4l2_fourcc == V4L2_PIX_FMT_P010) ? 2u : 1u;
                    gpu_done = sheng_vk_blit_copy(
                        drv->vk_blit,
                        dmabuf_fd, src_ino, size, stride, src_uv_off,
                        s->dmabuf_fd, s->dmabuf_ino, s->dmabuf_size, s->stride, s->uv_offset,
                        cw, ch, bpp, on_vk_blit_done, dec, cap_slot, &gseq);
                }
                if (gpu_done) {
                    s->pending_gpu_seq = gseq;
                    s->v4l2_cap_slot = -1;
                    s->crop_w = crop_w ? crop_w : s->width;
                    s->crop_h = crop_h ? crop_h : s->height;
                    s->decoded_seq = seq;
                    s->hidden_done = false;
                    return;
                }
            }
        }

        /* Synchronous CPU fallback (non-exported scratch fallback, reorder miss, or no vk_blit) */
        if (dmabuf_fd != s->dmabuf_fd) {
            uint8_t *src = (uint8_t *)mmap(NULL, size, PROT_READ, MAP_SHARED, dmabuf_fd, 0);
            uint8_t *dst = (uint8_t *)mmap(NULL, s->dmabuf_size, PROT_READ | PROT_WRITE, MAP_SHARED, s->dmabuf_fd, 0);
            if (src != MAP_FAILED && dst != MAP_FAILED) {
                sheng_dmabuf_sync(dmabuf_fd, DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ);
                sheng_dmabuf_sync(s->dmabuf_fd, DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE);
                if (v4l2_fourcc == V4L2_PIX_FMT_P010 && s->fourcc == VA_FOURCC_NV12) {
                    uint32_t cw = crop_w ? crop_w : s->width;
                    uint32_t ch = crop_h ? crop_h : s->height;
                    if (cw > s->width) cw = s->width;
                    if (ch > s->height) ch = s->height;
                    if (cw > s->stride) cw = s->stride;
                    if (cw * 2u > stride) cw = stride / 2u;
                    sheng_p010_to_nv12_planes(src, stride, src + src_uv_off,
                                              dst, s->stride, dst + s->uv_offset, cw, ch);
                } else if (s->stride == stride && s->uv_offset == src_uv_off && s->dmabuf_size >= size) {
                    memcpy(dst, src, size);
                } else {
                    uint32_t bpp = (v4l2_fourcc == V4L2_PIX_FMT_P010) ? 2u : 1u;
                    uint32_t cw = (crop_w ? crop_w : s->width) * bpp;
                    if (cw > s->stride) cw = s->stride;
                    if (cw > stride) cw = stride;
                    uint32_t ch = crop_h ? crop_h : s->height;
                    if (ch > s->height) ch = s->height;
                    for (uint32_t r = 0; r < ch; r++) {
                        size_t so = (size_t)r * stride;
                        size_t dof = (size_t)r * s->stride;
                        if (so + cw <= size && dof + cw <= s->dmabuf_size)
                            memcpy(dst + dof, src + so, cw);
                    }
                    uint32_t uvh = (ch + 1) / 2;
                    for (uint32_t r = 0; r < uvh; r++) {
                        size_t so = (size_t)src_uv_off + (size_t)r * stride;
                        size_t dof = (size_t)s->uv_offset + (size_t)r * s->stride;
                        if (so + cw <= size && dof + cw <= s->dmabuf_size)
                            memcpy(dst + dof, src + so, cw);
                    }
                }
                sheng_dmabuf_sync(s->dmabuf_fd, DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE);
                sheng_dmabuf_sync(dmabuf_fd, DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ);
            }
            if (src != MAP_FAILED) munmap(src, size);
            if (dst != MAP_FAILED) munmap(dst, s->dmabuf_size);
        }

        if (cap_slot >= 0 && dec) {
            iris3_dec_release_slot(dec, cap_slot);
        }
        s->v4l2_cap_slot = -1;
        s->crop_w = crop_w ? crop_w : s->width;
        s->crop_h = crop_h ? crop_h : s->height;
        s->decoded_seq = seq;
        s->hidden_done = false;
        return;
    }

    /* Release any old buffer or V4L2 slot owned by this surface */
    surface_release_dmabuf(drv, s);

    s->dmabuf_fd = dmabuf_fd;
    s->dmabuf_ino = fd_get_ino(dmabuf_fd);
    s->dmabuf_owned = false;
    s->imported_ext = false;
    s->v4l2_cap_slot = cap_slot;
    s->dmabuf_size = size;
    s->stride = stride;
    s->aligned_h = aligned_h;
    s->uv_offset = stride * aligned_h;
    s->crop_w = crop_w ? crop_w : s->width;
    s->crop_h = crop_h ? crop_h : s->height;
    s->fourcc = (v4l2_fourcc == V4L2_PIX_FMT_P010) ? VA_FOURCC_P010 : VA_FOURCC_NV12;
    s->decoded_seq = seq;
    s->hidden_done = false;
    s->pin_order = ++drv->pin_seq;
}

/* Called by Iris3Dec when capture slot pool is running low or tearing down */
static bool on_iris3_reclaim(void *user, Iris3Dec *dec) {
    ShengDriver *drv = (ShengDriver *)user;
    if (drv->vk_blit) {
        uint32_t before = dec->cap_queued_cnt;
        sheng_vk_blit_poll(drv->vk_blit);
        if (dec->direct_mode) {
            uint32_t first = dec->scratch_first < dec->cap_count ? dec->scratch_first : 0;
            for (uint32_t i = first; i < dec->cap_count; i++) {
                if (!dec->cap_in_v4l2[i] && !dec->cap_pinned[i]) return true;
            }
            sheng_vk_blit_drain_user(drv->vk_blit, dec);
            for (uint32_t i = first; i < dec->cap_count; i++) {
                if (!dec->cap_in_v4l2[i] && !dec->cap_pinned[i]) return true;
            }
            return false;
        }
        if (dec->cap_queued_cnt > before) return true;
        sheng_vk_blit_drain_user(drv->vk_blit, dec);
        if (dec->cap_queued_cnt > before) return true;
    }
    if (dec->direct_mode) return false;
    ShengSurface *oldest = NULL;
    for (int i = 1; i < MAX_SURFACES; i++) {
        ShengSurface *s = &drv->surfaces[i];
        if (!s->in_use || s->v4l2_cap_slot < 0) continue;
        if (!s->dec_ctx || s->dec_ctx->dec != dec) continue;
        if (!oldest || s->pin_order < oldest->pin_order) {
            oldest = s;
        }
    }
    if (!oldest) return false;
    if (!surface_promote_from_v4l2(drv, oldest)) {
        /* Fallback: release slot directly so VPU never deadlocks */
        surface_release_v4l2_slot(oldest);
    }
    return true;
}

static bool submit_av1_frame_locked(ShengDriver *drv, ShengContext *c, const Av1PendingFrame *pf,
                                    uint8_t refresh_flags, bool emit_show_frame, bool commit_dpb) {
    if (!drv || !c || !c->dec || !pf) return false;
    bb_reset(&c->bs_buf);
    if (!synth_av1_serialize(c, pf, refresh_flags, emit_show_frame, commit_dpb, &c->bs_buf) ||
        c->bs_buf.error || c->bs_buf.len == 0) {
        sheng_va_log("EndPicture AV1 serialize failed len=%zu", c->bs_buf.len);
        return false;
    }

    if (!emit_show_frame) {
        /* DPB-only hidden re-commit: no display surface attached (sid=0) */
        uint32_t seq = 0;
        return iris3_dec_submit_direct(c->dec, c->bs_buf.data, c->bs_buf.len,
                                       0, true, -1, 0, 0, 0, 0, 0, &seq) == 0;
    }

    ShengSurface *target = drv_find_surface(drv, pf->target_id);
    ShengSurface *out_target = drv_find_surface(drv, pf->display_target_id);
    if (!out_target) out_target = target;
    if (!out_target) {
        uint32_t seq = 0;
        return iris3_dec_submit_direct(c->dec, c->bs_buf.data, c->bs_buf.len,
                                       0, true, -1, 0, 0, 0, 0, 0, &seq) == 0;
    }

    if (out_target != target) {
        if (drv->vk_blit && out_target->pending_gpu_seq != 0) {
            sheng_vk_blit_wait_seq(drv->vk_blit, out_target->pending_gpu_seq);
            out_target->pending_gpu_seq = 0;
        }
        surface_release_v4l2_slot(out_target);
        out_target->dec_ctx = c;
        out_target->use_order = ++drv->surf_seq;
    }

    bool want_p010 = (out_target->fourcc == VA_FOURCC_P010 ||
                      out_target->rt_format == VA_RT_FORMAT_YUV420_10);
    c->dec->pix_fourcc = want_p010 ? V4L2_PIX_FMT_P010 : V4L2_PIX_FMT_NV12;

    if (c->dec->direct_mode && out_target->dmabuf_fd < 0) {
        surface_ensure_dmabuf_for_dec(drv, out_target, c->dec);
    }

    uint32_t seq = 0;
    if (iris3_dec_submit_direct(c->dec, c->bs_buf.data, c->bs_buf.len,
                                out_target->id, false,
                                out_target->dmabuf_fd, out_target->dmabuf_ino,
                                out_target->dmabuf_size, out_target->stride,
                                out_target->aligned_h,
                                va_fourcc_to_v4l2_pixfmt(out_target->fourcc),
                                &seq) < 0) {
        return false;
    }
    out_target->submitted_seq = seq;
    if (target && out_target != target) {
        target->submitted_seq = seq;
        target->decoded_seq = seq;
        target->hidden_done = true;
    }
    return true;
}

static void maybe_flush_av1_pending_locked(ShengDriver *drv, ShengSurface *s) {
    if (!s || !s->dec_ctx) return;
    ShengContext *c = s->dec_ctx;
    if (c->profile != VAProfileAV1Profile0) return;
    if (!c->av1.pending.valid || c->av1.pending.displayed) return;
    if (s->id != c->av1.pending.display_target_id &&
        s->id != c->av1.pending.target_id &&
        s->id != c->av1.pending.ref_surf) {
        return;
    }
    /*
     * Early display flush before next frame's ref_frame_map is known:
     * submit with refresh_frame_flags=0 so Iris3 produces exact display pixels
     * without evicting any of the 8 DPB slots. When the next frame arrives, if
     * ref_frame_map actually references this frame, we commit its exact DPB slot(s)
     * with a hidden show_frame=0 re-submit before decoding the next frame.
     */
    if (submit_av1_frame_locked(drv, c, &c->av1.pending, 0x00u, true, false)) {
        c->av1.pending.displayed = true;
    }
}

static VAStatus sync_surface_locked(ShengDriver *drv, ShengSurface *s) {
    if (!s) return VA_STATUS_SUCCESS;
    maybe_flush_av1_pending_locked(drv, s);
    if (s->dec_ctx && s->dec_ctx->dec && s->submitted_seq != 0 && s->decoded_seq < s->submitted_seq) {
        Iris3Dec *dec = s->dec_ctx->dec;
        /* Fast poll loop (typical decode latency is 1-5ms) */
        for (int i = 0; i < 40; i++) {
            iris3_dec_poll_drain(dec, 5);
            if (s->decoded_seq >= s->submitted_seq) break;
        }
        if (s->decoded_seq < s->submitted_seq) {
            /* If still held in hardware reorder buffer (e.g. EOS on B-frame HEVC), flush */
            sheng_va_log("sync_surface(%u) pending (sub=%u dec=%u) -> flushing VPU",
                         s->id, s->submitted_seq, s->decoded_seq);
            iris3_dec_flush(dec);
            for (int i = 0; i < 20 && s->decoded_seq < s->submitted_seq; i++) {
                iris3_dec_poll_drain(dec, 10);
            }
        }
    }
    if (drv && drv->vk_blit && s->pending_gpu_seq != 0) {
        sheng_vk_blit_wait_seq(drv->vk_blit, s->pending_gpu_seq);
        s->pending_gpu_seq = 0;
    }
    return VA_STATUS_SUCCESS;
}

/* ==================== VA-API VTABLE ==================== */

static VAStatus sheng_QueryConfigProfiles(VADriverContextP ctx, VAProfile *list, int *num_profiles) {
    (void)ctx;
    int cnt = (int)(sizeof(kSupportedProfiles) / sizeof(kSupportedProfiles[0]));
    memcpy(list, kSupportedProfiles, sizeof(kSupportedProfiles));
    *num_profiles = cnt;
    return VA_STATUS_SUCCESS;
}

static VAStatus sheng_QueryConfigEntrypoints(VADriverContextP ctx, VAProfile profile,
                                             VAEntrypoint *entrypoints, int *num_entrypoints) {
    (void)ctx;
    int c = 0;
    switch (profile) {
        case VAProfileNone:
            entrypoints[c++] = VAEntrypointVideoProc;
            break;
        case VAProfileH264ConstrainedBaseline:
        case VAProfileH264Main:
        case VAProfileH264High:
        case VAProfileHEVCMain:
            entrypoints[c++] = VAEntrypointVLD;
            entrypoints[c++] = VAEntrypointEncSlice;
            break;
        case VAProfileHEVCMain10:
        case VAProfileVP9Profile0:
        case VAProfileVP9Profile2:
        case VAProfileAV1Profile0:
            entrypoints[c++] = VAEntrypointVLD;
            break;
        default:
            sheng_va_trace("QueryConfigEntrypoints unsupported prof=%d", profile);
            *num_entrypoints = 0;
            return VA_STATUS_ERROR_UNSUPPORTED_PROFILE;
    }
    *num_entrypoints = c;
    return VA_STATUS_SUCCESS;
}

static VAStatus sheng_GetConfigAttributes(VADriverContextP ctx, VAProfile profile,
                                          VAEntrypoint entrypoint,
                                          VAConfigAttrib *attrib_list, int num_attribs) {
    (void)ctx;
    for (int i = 0; i < num_attribs; i++) {
        switch (attrib_list[i].type) {
            case VAConfigAttribRTFormat:
                attrib_list[i].value = (entrypoint == VAEntrypointEncSlice)
                    ? VA_RT_FORMAT_YUV420
                    : rt_format_for_profile(profile);
                break;
            case VAConfigAttribRateControl:
                attrib_list[i].value = VA_RC_CBR | VA_RC_VBR | VA_RC_CQP;
                break;
            case VAConfigAttribEncPackedHeaders:
                attrib_list[i].value = VA_ENC_PACKED_HEADER_SEQUENCE |
                                       VA_ENC_PACKED_HEADER_PICTURE |
                                       VA_ENC_PACKED_HEADER_SLICE |
                                       VA_ENC_PACKED_HEADER_RAW_DATA |
                                       VA_ENC_PACKED_HEADER_MISC;
                break;
            case VAConfigAttribEncMaxRefFrames:
                attrib_list[i].value = 1u | (0u << 16);
                break;
            case VAConfigAttribEncMaxSlices:
                attrib_list[i].value = 1;
                break;
            case VAConfigAttribEncSliceStructure:
                attrib_list[i].value = VA_ENC_SLICE_STRUCTURE_ARBITRARY_MACROBLOCKS;
                break;
            case VAConfigAttribEncQualityRange:
                attrib_list[i].value = 1;
                break;
            case VAConfigAttribEncHEVCFeatures: {
                VAConfigAttribValEncHEVCFeatures f = { .value = 0 };
                f.bits.separate_colour_planes = VA_FEATURE_NOT_SUPPORTED;
                f.bits.scaling_lists = VA_FEATURE_SUPPORTED;
                f.bits.amp = VA_FEATURE_SUPPORTED;
                f.bits.sao = VA_FEATURE_SUPPORTED;
                f.bits.pcm = VA_FEATURE_NOT_SUPPORTED;
                f.bits.temporal_mvp = VA_FEATURE_SUPPORTED;
                f.bits.strong_intra_smoothing = VA_FEATURE_SUPPORTED;
                f.bits.dependent_slices = VA_FEATURE_NOT_SUPPORTED;
                f.bits.sign_data_hiding = VA_FEATURE_NOT_SUPPORTED;
                f.bits.constrained_intra_pred = VA_FEATURE_SUPPORTED;
                f.bits.transform_skip = VA_FEATURE_NOT_SUPPORTED;
                f.bits.cu_qp_delta = VA_FEATURE_SUPPORTED;
                f.bits.weighted_prediction = VA_FEATURE_NOT_SUPPORTED;
                f.bits.transquant_bypass = VA_FEATURE_NOT_SUPPORTED;
                f.bits.deblocking_filter_disable = VA_FEATURE_NOT_SUPPORTED;
                attrib_list[i].value = f.value;
                break;
            }
            case VAConfigAttribEncHEVCBlockSizes: {
                VAConfigAttribValEncHEVCBlockSizes bs = { .value = 0 };
                bs.bits.log2_max_coding_tree_block_size_minus3 = 2; /* 32x32 CTU */
                bs.bits.log2_min_coding_tree_block_size_minus3 = 2;
                bs.bits.log2_min_luma_coding_block_size_minus3 = 0; /* 8x8 */
                bs.bits.log2_max_luma_transform_block_size_minus2 = 3; /* 32x32 */
                bs.bits.log2_min_luma_transform_block_size_minus2 = 0; /* 4x4 */
                bs.bits.max_max_transform_hierarchy_depth_inter = 2;
                bs.bits.min_max_transform_hierarchy_depth_inter = 0;
                bs.bits.max_max_transform_hierarchy_depth_intra = 2;
                bs.bits.min_max_transform_hierarchy_depth_intra = 0;
                attrib_list[i].value = bs.value;
                break;
            }
            case VAConfigAttribDecSliceMode:
                attrib_list[i].value = VA_DEC_SLICE_MODE_NORMAL;
                break;
            case VAConfigAttribMaxPictureWidth:
                attrib_list[i].value = 8192;
                break;
            case VAConfigAttribMaxPictureHeight:
                attrib_list[i].value = 8192;
                break;
            default:
                attrib_list[i].value = VA_ATTRIB_NOT_SUPPORTED;
                break;
        }
    }
    return VA_STATUS_SUCCESS;
}

static VAStatus sheng_CreateConfig(VADriverContextP ctx, VAProfile profile,
                                   VAEntrypoint entrypoint, VAConfigAttrib *attrib_list,
                                   int num_attribs, VAConfigID *config_id) {
    ShengDriver *drv = (ShengDriver *)ctx->pDriverData;
    pthread_mutex_lock(&drv->lock);
    int idx = -1;
    for (int i = 1; i < MAX_CONFIGS; i++) {
        if (!drv->configs[i].in_use) { idx = i; break; }
    }
    if (idx < 0) {
        pthread_mutex_unlock(&drv->lock);
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }
    ShengConfig *cfg = &drv->configs[idx];
    memset(cfg, 0, sizeof(*cfg));
    cfg->in_use = true;
    cfg->profile = profile;
    cfg->entrypoint = entrypoint;
    cfg->rt_format = (entrypoint == VAEntrypointEncSlice) ? VA_RT_FORMAT_YUV420 : rt_format_for_profile(profile);
    cfg->rc_mode = VA_RC_CBR;

    int c = 0;
    bool has_rt = false;
    if (attrib_list && num_attribs > 0) {
        for (int i = 0; i < num_attribs && c < 16; i++) {
            cfg->attribs[c++] = attrib_list[i];
            if (attrib_list[i].type == VAConfigAttribRTFormat) {
                has_rt = true;
                cfg->rt_format = attrib_list[i].value;
            } else if (attrib_list[i].type == VAConfigAttribRateControl) {
                cfg->rc_mode = attrib_list[i].value;
            }
        }
    }
    if (!has_rt && c < 16) {
        cfg->attribs[c++] = (VAConfigAttrib){
            .type = VAConfigAttribRTFormat,
            .value = cfg->rt_format,
        };
    }
    if (entrypoint == VAEntrypointEncSlice && num_attribs == 0 && c < 16) {
        cfg->attribs[c++] = (VAConfigAttrib){
            .type = VAConfigAttribRateControl,
            .value = VA_RC_CBR | VA_RC_VBR | VA_RC_CQP,
        };
    }
    cfg->num_attribs = c;
    *config_id = (VAConfigID)idx;
    sheng_va_trace("CreateConfig id=%u prof=%d ep=%d rt=0x%x rc=0x%x", *config_id, profile, entrypoint, cfg->rt_format, cfg->rc_mode);
    pthread_mutex_unlock(&drv->lock);
    return VA_STATUS_SUCCESS;
}

static VAStatus sheng_DestroyConfig(VADriverContextP ctx, VAConfigID config_id) {
    ShengDriver *drv = (ShengDriver *)ctx->pDriverData;
    pthread_mutex_lock(&drv->lock);
    ShengConfig *cfg = drv_find_config(drv, config_id);
    if (cfg) cfg->in_use = false;
    pthread_mutex_unlock(&drv->lock);
    return VA_STATUS_SUCCESS;
}

static VAStatus sheng_QueryConfigAttributes(VADriverContextP ctx, VAConfigID config_id,
                                            VAProfile *profile, VAEntrypoint *entrypoint,
                                            VAConfigAttrib *attrib_list, int *num_attribs) {
    ShengDriver *drv = (ShengDriver *)ctx->pDriverData;
    pthread_mutex_lock(&drv->lock);
    ShengConfig *cfg = drv_find_config(drv, config_id);
    if (!cfg) {
        pthread_mutex_unlock(&drv->lock);
        return VA_STATUS_ERROR_INVALID_CONFIG;
    }
    if (profile) *profile = cfg->profile;
    if (entrypoint) *entrypoint = cfg->entrypoint;
    if (attrib_list) memcpy(attrib_list, cfg->attribs, (size_t)cfg->num_attribs * sizeof(VAConfigAttrib));
    if (num_attribs) *num_attribs = cfg->num_attribs;
    pthread_mutex_unlock(&drv->lock);
    return VA_STATUS_SUCCESS;
}

static VAStatus sheng_QuerySurfaceAttributes(VADriverContextP ctx, VAConfigID config_id,
                                             VASurfaceAttrib *attrib_list, unsigned int *num_attribs) {
    ShengDriver *drv = (ShengDriver *)ctx->pDriverData;
    pthread_mutex_lock(&drv->lock);
    ShengConfig *cfg = drv_find_config(drv, config_id);
    VAProfile prof = cfg ? cfg->profile : VAProfileH264Main;
    VAEntrypoint ep = cfg ? cfg->entrypoint : VAEntrypointVLD;
    pthread_mutex_unlock(&drv->lock);

    VASurfaceAttrib out[20];
    int c = 0;
    if (ep == VAEntrypointVideoProc) {
        static const uint32_t kVppFourccs[] = {
            VA_FOURCC_NV12, VA_FOURCC_P010, VA_FOURCC_I420,
            VA_FOURCC_BGRX, VA_FOURCC_BGRA, VA_FOURCC_RGBX, VA_FOURCC_RGBA,
            VA_FOURCC_XRGB, VA_FOURCC_ARGB, VA_FOURCC_XBGR, VA_FOURCC_ABGR,
        };
        for (size_t i = 0; i < sizeof(kVppFourccs) / sizeof(kVppFourccs[0]); i++) {
            out[c++] = (VASurfaceAttrib){
                .type = VASurfaceAttribPixelFormat,
                .flags = VA_SURFACE_ATTRIB_GETTABLE | VA_SURFACE_ATTRIB_SETTABLE,
                .value = { .type = VAGenericValueTypeInteger, .value = { .i = (int)kVppFourccs[i] } }
            };
        }
    } else {
        out[c++] = (VASurfaceAttrib){
            .type = VASurfaceAttribPixelFormat,
            .flags = VA_SURFACE_ATTRIB_GETTABLE | VA_SURFACE_ATTRIB_SETTABLE,
            .value = { .type = VAGenericValueTypeInteger, .value = { .i = VA_FOURCC_NV12 } }
        };
        if (ep == VAEntrypointVLD &&
            (prof == VAProfileHEVCMain10 || prof == VAProfileVP9Profile2 || prof == VAProfileAV1Profile0)) {
            out[c++] = (VASurfaceAttrib){
                .type = VASurfaceAttribPixelFormat,
                .flags = VA_SURFACE_ATTRIB_GETTABLE | VA_SURFACE_ATTRIB_SETTABLE,
                .value = { .type = VAGenericValueTypeInteger, .value = { .i = VA_FOURCC_P010 } }
            };
        }
    }
    int min_dim = (ep == VAEntrypointVideoProc) ? 16 : ((ep == VAEntrypointEncSlice) ? 128 : 96);
    out[c++] = (VASurfaceAttrib){
        .type = VASurfaceAttribMinWidth,
        .flags = VA_SURFACE_ATTRIB_GETTABLE,
        .value = { .type = VAGenericValueTypeInteger, .value = { .i = min_dim } }
    };
    out[c++] = (VASurfaceAttrib){
        .type = VASurfaceAttribMaxWidth,
        .flags = VA_SURFACE_ATTRIB_GETTABLE,
        .value = { .type = VAGenericValueTypeInteger, .value = { .i = 8192 } }
    };
    out[c++] = (VASurfaceAttrib){
        .type = VASurfaceAttribMinHeight,
        .flags = VA_SURFACE_ATTRIB_GETTABLE,
        .value = { .type = VAGenericValueTypeInteger, .value = { .i = min_dim } }
    };
    out[c++] = (VASurfaceAttrib){
        .type = VASurfaceAttribMaxHeight,
        .flags = VA_SURFACE_ATTRIB_GETTABLE,
        .value = { .type = VAGenericValueTypeInteger, .value = { .i = 8192 } }
    };
    out[c++] = (VASurfaceAttrib){
        .type = VASurfaceAttribMemoryType,
        .flags = VA_SURFACE_ATTRIB_GETTABLE | VA_SURFACE_ATTRIB_SETTABLE,
        .value = { .type = VAGenericValueTypeInteger, .value = { .i = VA_SURFACE_ATTRIB_MEM_TYPE_VA | VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2 } }
    };

    if (!attrib_list) {
        *num_attribs = (unsigned int)c;
        return VA_STATUS_SUCCESS;
    }
    if (*num_attribs < (unsigned int)c) {
        *num_attribs = (unsigned int)c;
        return VA_STATUS_ERROR_MAX_NUM_EXCEEDED;
    }
    memcpy(attrib_list, out, (size_t)c * sizeof(VASurfaceAttrib));
    *num_attribs = (unsigned int)c;
    return VA_STATUS_SUCCESS;
}

static VAStatus sheng_CreateSurfaces2(VADriverContextP ctx, unsigned int format,
                                      unsigned int width, unsigned int height,
                                      VASurfaceID *surfaces, unsigned int num_surfaces,
                                      VASurfaceAttrib *attrib_list, unsigned int num_attribs) {
    ShengDriver *drv = (ShengDriver *)ctx->pDriverData;
    uint32_t req_fourcc = VA_FOURCC_NV12;
    if (format == VA_RT_FORMAT_YUV420_10) req_fourcc = VA_FOURCC_P010;
    else if (format == VA_RT_FORMAT_RGB32) req_fourcc = VA_FOURCC_ARGB;
    uint32_t mem_type = VA_SURFACE_ATTRIB_MEM_TYPE_VA;
    void *ext_desc_ptr = NULL;

    for (unsigned int i = 0; i < num_attribs; i++) {
        if (attrib_list[i].type == VASurfaceAttribPixelFormat) {
            req_fourcc = (uint32_t)attrib_list[i].value.value.i;
        } else if (attrib_list[i].type == VASurfaceAttribMemoryType) {
            mem_type = (uint32_t)attrib_list[i].value.value.i;
        } else if (attrib_list[i].type == VASurfaceAttribExternalBufferDescriptor) {
            ext_desc_ptr = attrib_list[i].value.value.p;
        }
    }

    pthread_mutex_lock(&drv->lock);
    unsigned int created = 0;
    for (unsigned int n = 0; n < num_surfaces; n++) {
        /*
         * Workaround for Chrome VaapiVideoDecoder 10-bit P010->NV12 pool mismatch:
         * ANGLE-Vulkan on Turnip cannot import DRM_FORMAT_P010, so ExportSurfaceHandle
         * exports linear NV12. Chrome renders those NV12 frames cleanly and closes the
         * exported dup_fd, but PlatformVideoFramePool refuses to recycle NV12!=P010
         * and never calls vaDestroySurfaces on old IDs until teardown, exhausting
         * MAX_SURFACES + leaking FDs after ~8.5s.
         *
         * Keep the 32 most recent P010-downgraded surfaces intact (>2x max HEVC DPB +
         * display queue) and recycle the oldest orphaned surface + its warm dmabuf/VkImage!
         */
        ShengSurface *reclaimed = NULL;
        int reclaimed_fd = -1;
        uint64_t reclaimed_ino = 0;
        uint32_t reclaimed_size = 0, reclaimed_stride = 0, reclaimed_ah = 0, reclaimed_uv = 0;
        if (mem_type == VA_SURFACE_ATTRIB_MEM_TYPE_VA &&
            (req_fourcc == VA_FOURCC_P010 || format == VA_RT_FORMAT_YUV420_10) &&
            !sheng_export_p010_enabled()) {
            int p010_cnt = 0;
            ShengSurface *oldest = NULL;
            for (int i = 1; i < MAX_SURFACES; i++) {
                ShengSurface *cand = &drv->surfaces[i];
                if (!cand->in_use || !cand->p010_downgraded) continue;
                if (cand->width != width || cand->height != height) continue;
                p010_cnt++;
                if (!oldest || cand->use_order < oldest->use_order) {
                    oldest = cand;
                }
            }
            if (p010_cnt >= 32 && oldest) {
                if (drv->vk_blit && oldest->pending_gpu_seq != 0) {
                    sheng_vk_blit_wait_seq(drv->vk_blit, oldest->pending_gpu_seq);
                    oldest->pending_gpu_seq = 0;
                }
                surface_release_v4l2_slot(oldest);
                if (oldest->dmabuf_owned && oldest->dmabuf_fd >= 0 && oldest->fourcc == VA_FOURCC_NV12) {
                    reclaimed_fd = oldest->dmabuf_fd;
                    reclaimed_ino = oldest->dmabuf_ino;
                    reclaimed_size = oldest->dmabuf_size;
                    reclaimed_stride = oldest->stride;
                    reclaimed_ah = oldest->aligned_h;
                    reclaimed_uv = oldest->uv_offset;
                    oldest->dmabuf_fd = -1;
                    oldest->dmabuf_ino = 0;
                    oldest->dmabuf_owned = false;
                } else {
                    surface_release_dmabuf(drv, oldest);
                }
                oldest->dec_ctx = NULL;
                oldest->in_use = false;
                reclaimed = oldest;
            }
        }

        int idx = -1;
        if (reclaimed) {
            idx = (int)reclaimed->id;
        } else {
            for (int i = 1; i < MAX_SURFACES; i++) {
                if (!drv->surfaces[i].in_use) { idx = i; break; }
            }
        }
        if (idx < 0) {
            if (reclaimed_fd >= 0) {
                if (drv->vk_blit && reclaimed_ino) sheng_vk_blit_evict_ino(drv->vk_blit, reclaimed_ino);
                close(reclaimed_fd);
            }
            for (unsigned int k = 0; k < created; k++) {
                ShengSurface *s = drv_find_surface(drv, surfaces[k]);
                if (s) { surface_release_dmabuf(drv, s); s->in_use = false; }
            }
            pthread_mutex_unlock(&drv->lock);
            return VA_STATUS_ERROR_ALLOCATION_FAILED;
        }
        ShengSurface *s = &drv->surfaces[idx];
        memset(s, 0, sizeof(*s));
        s->in_use = true;
        s->id = (VASurfaceID)idx;
        s->width = width;
        s->height = height;
        s->rt_format = format;
        s->fourcc = req_fourcc;
        s->dmabuf_fd = -1;
        s->v4l2_cap_slot = -1;
        s->crop_w = width;
        s->crop_h = height;
        s->use_order = ++drv->surf_seq;
        if (reclaimed_fd >= 0) {
            /* Attach warm NV12 dmabuf directly (0 dma_heap alloc, 0 VkBuffer/VkImage re-import!) */
            s->dmabuf_fd = reclaimed_fd;
            s->dmabuf_ino = reclaimed_ino;
            s->dmabuf_owned = true;
            s->dmabuf_size = reclaimed_size;
            s->stride = reclaimed_stride;
            s->aligned_h = reclaimed_ah;
            s->uv_offset = reclaimed_uv;
            s->fourcc = VA_FOURCC_NV12;
            s->p010_downgraded = true;
        }

        /* Handle external DRM_PRIME_2 DMA-BUF import (Chrome zero-copy encode & VPP targets!) */
        if (mem_type == VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2 && ext_desc_ptr) {
            const VADRMPRIMESurfaceDescriptor *desc = &((const VADRMPRIMESurfaceDescriptor *)ext_desc_ptr)[n];
            if (desc->num_objects > 0 && desc->objects[0].fd >= 0) {
                int dup_fd = fcntl(desc->objects[0].fd, F_DUPFD_CLOEXEC, 0);
                if (dup_fd >= 0) {
                    s->dmabuf_fd = dup_fd;
                    s->dmabuf_ino = fd_get_ino(dup_fd);
                    s->imported_ext = true;
                    s->dmabuf_owned = false;
                    s->dmabuf_size = desc->objects[0].size;
                    if (desc->num_layers >= 1 && desc->layers[0].drm_format) {
                        uint32_t mapped = drm_format_to_va_fourcc(desc->layers[0].drm_format);
                        if (is_rgb32_va_fourcc(mapped) || mapped == VA_FOURCC_NV12 ||
                            mapped == VA_FOURCC_P010 || mapped == VA_FOURCC_I420 || mapped == VA_FOURCC_YV12) {
                            s->fourcc = mapped;
                        }
                    } else if (desc->fourcc) {
                        s->fourcc = drm_format_to_va_fourcc(desc->fourcc);
                    }
                    if (desc->num_layers >= 1) {
                        s->stride = desc->layers[0].pitch[0];
                        if (is_rgb32_va_fourcc(s->fourcc)) {
                            s->uv_offset = 0;
                            s->aligned_h = height;
                            if (s->dmabuf_size == 0) s->dmabuf_size = s->stride * height;
                        } else {
                            if (desc->num_layers >= 2) {
                                s->uv_offset = desc->layers[1].offset[0];
                            } else if (desc->layers[0].num_planes >= 2) {
                                s->uv_offset = desc->layers[0].offset[1];
                            } else {
                                s->uv_offset = s->stride * height;
                            }
                            s->aligned_h = s->stride ? (s->uv_offset / s->stride) : height;
                            if (s->dmabuf_size == 0) {
                                s->dmabuf_size = s->uv_offset + s->stride * ((height + 1) / 2);
                            }
                        }
                    }
                    if (s->dmabuf_size == 0) {
                        off_t fsz = lseek(dup_fd, 0, SEEK_END);
                        if (fsz > 0) s->dmabuf_size = (uint32_t)fsz;
                    }
                }
            }
        }

        surfaces[n] = s->id;
        created++;
    }
    sheng_va_trace("CreateSurfaces2 n=%u %ux%u fmt=0x%x fourcc=%.4s mem=%u first=%u",
                   num_surfaces, width, height, format, (char *)&req_fourcc, mem_type, num_surfaces ? surfaces[0] : 0);
    pthread_mutex_unlock(&drv->lock);
    return VA_STATUS_SUCCESS;
}

static VAStatus sheng_CreateSurfaces(VADriverContextP ctx, int width, int height, int format,
                                     int num_surfaces, VASurfaceID *surfaces) {
    return sheng_CreateSurfaces2(ctx, (unsigned int)format, (unsigned int)width,
                                 (unsigned int)height, surfaces, (unsigned int)num_surfaces,
                                 NULL, 0);
}

static VAStatus sheng_DestroySurfaces(VADriverContextP ctx, VASurfaceID *surface_list, int num_surfaces) {
    ShengDriver *drv = (ShengDriver *)ctx->pDriverData;
    pthread_mutex_lock(&drv->lock);
    for (int i = 0; i < num_surfaces; i++) {
        ShengSurface *s = drv_find_surface(drv, surface_list[i]);
        if (s) {
            surface_release_dmabuf(drv, s);
            s->dec_ctx = NULL;
            s->in_use = false;
        }
    }
    pthread_mutex_unlock(&drv->lock);
    return VA_STATUS_SUCCESS;
}

static uint32_t va_profile_to_v4l2_codec(VAProfile p) {
    switch (p) {
        case VAProfileH264ConstrainedBaseline:
        case VAProfileH264Main:
        case VAProfileH264High:
            return V4L2_PIX_FMT_H264;
        case VAProfileHEVCMain:
        case VAProfileHEVCMain10:
            return V4L2_PIX_FMT_HEVC;
        case VAProfileVP9Profile0:
        case VAProfileVP9Profile2:
            return V4L2_PIX_FMT_VP9;
        case VAProfileAV1Profile0:
            return V4L2_PIX_FMT_AV1;
        default:
            return 0;
    }
}

static VAStatus sheng_CreateContext(VADriverContextP ctx, VAConfigID config_id,
                                    int picture_width, int picture_height, int flag,
                                    VASurfaceID *render_targets, int num_render_targets,
                                    VAContextID *context_id) {
    (void)flag; (void)render_targets; (void)num_render_targets;
    ShengDriver *drv = (ShengDriver *)ctx->pDriverData;
    pthread_mutex_lock(&drv->lock);
    ShengConfig *cfg = drv_find_config(drv, config_id);
    if (!cfg) {
        pthread_mutex_unlock(&drv->lock);
        return VA_STATUS_ERROR_INVALID_CONFIG;
    }

    int idx = -1;
    for (int i = 1; i < MAX_CONTEXTS; i++) {
        if (!drv->contexts[i].in_use) { idx = i; break; }
    }
    if (idx < 0) {
        pthread_mutex_unlock(&drv->lock);
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }

    ShengContext *c = &drv->contexts[idx];
    memset(c, 0, sizeof(*c));
    c->in_use = true;
    c->id = (VAContextID)idx;
    c->config_id = config_id;
    c->profile = cfg->profile;
    c->entrypoint = cfg->entrypoint;
    c->width = (uint32_t)(picture_width > 0 ? picture_width : 1280);
    c->height = (uint32_t)(picture_height > 0 ? picture_height : 720);
    c->rt_format = cfg->rt_format;
    c->enc_bitrate = 2000000;
    c->enc_fps_num = 30;
    c->enc_fps_den = 1;
    c->enc_gop = 60;
    bb_init(&c->bs_buf, 65536);

    if (c->entrypoint == VAEntrypointVLD) {
        uint32_t v4l2_codec = va_profile_to_v4l2_codec(c->profile);
        bool want_10bit = (c->profile == VAProfileHEVCMain10 || c->profile == VAProfileVP9Profile2 ||
                           c->rt_format == VA_RT_FORMAT_YUV420_10);
        if (!want_10bit && render_targets && num_render_targets > 0) {
            ShengSurface *rs = drv_find_surface(drv, render_targets[0]);
            if (rs && (rs->fourcc == VA_FOURCC_P010 || rs->rt_format == VA_RT_FORMAT_YUV420_10)) {
                want_10bit = true;
            }
        }
        uint32_t pix_fmt = want_10bit ? V4L2_PIX_FMT_P010 : V4L2_PIX_FMT_NV12;
        c->dec = iris3_dec_create(drv->heap_fd, v4l2_codec, pix_fmt, c->width, c->height,
                                  on_iris3_frame, on_iris3_reclaim, on_iris3_cap_evict, drv);
        if (!c->dec) {
            bb_free(&c->bs_buf);
            c->in_use = false;
            pthread_mutex_unlock(&drv->lock);
            return VA_STATUS_ERROR_OPERATION_FAILED;
        }
    }
    /* Encoder Iris3Enc is lazily created on first frame once VAEncSequenceParameterBuffer arrives */

    *context_id = c->id;
    sheng_va_log("CreateContext id=%u profile=%d ep=%d %ux%u", c->id, c->profile, c->entrypoint, c->width, c->height);
    pthread_mutex_unlock(&drv->lock);
    return VA_STATUS_SUCCESS;
}

static VAStatus sheng_DestroyContext(VADriverContextP ctx, VAContextID context_id) {
    ShengDriver *drv = (ShengDriver *)ctx->pDriverData;
    pthread_mutex_lock(&drv->lock);
    ShengContext *c = drv_find_context(drv, context_id);
    if (c) {
        /* Flush any deferred AV1 frame and drain all in-flight decoded surfaces BEFORE
         * tearing down Iris3Dec (prevents losing tail frames on mid-stream ABR DRC!). */
        if (c->dec) {
            if (c->profile == VAProfileAV1Profile0 &&
                c->av1.pending.valid && !c->av1.pending.displayed) {
                if (submit_av1_frame_locked(drv, c, &c->av1.pending, 0x00u, true, false)) {
                    c->av1.pending.displayed = true;
                }
            }
            bool any_pending = false;
            for (int i = 1; i < MAX_SURFACES; i++) {
                ShengSurface *s = &drv->surfaces[i];
                if (s->in_use && s->dec_ctx == c &&
                    s->submitted_seq != 0 && s->decoded_seq < s->submitted_seq) {
                    any_pending = true;
                    break;
                }
            }
            if (any_pending) {
                iris3_dec_flush(c->dec);
                for (int tries = 0; tries < 30; tries++) {
                    bool still = false;
                    for (int i = 1; i < MAX_SURFACES; i++) {
                        ShengSurface *s = &drv->surfaces[i];
                        if (s->in_use && s->dec_ctx == c &&
                            s->submitted_seq != 0 && s->decoded_seq < s->submitted_seq) {
                            still = true;
                            break;
                        }
                    }
                    if (!still) break;
                    iris3_dec_poll_drain(c->dec, 10);
                }
            }
        }
        /* Promote any surfaces still pinning V4L2 slots of this context before destroying dec */
        for (int i = 1; i < MAX_SURFACES; i++) {
            ShengSurface *s = &drv->surfaces[i];
            if (s->in_use && s->dec_ctx == c) {
                if (s->v4l2_cap_slot >= 0) {
                    if (!surface_promote_from_v4l2(drv, s)) {
                        surface_release_v4l2_slot(s);
                    }
                }
                s->dec_ctx = NULL;
            }
        }
        if (c->dec) { iris3_dec_destroy(c->dec); c->dec = NULL; }
        if (c->enc) { iris3_enc_destroy(c->enc); c->enc = NULL; }
        av1_synth_cleanup(&c->av1);
        free(c->enc_bs_tmp);
        c->enc_bs_tmp = NULL;
        bb_free(&c->bs_buf);
        c->in_use = false;
    }
    pthread_mutex_unlock(&drv->lock);
    return VA_STATUS_SUCCESS;
}

static VAStatus sheng_CreateBuffer(VADriverContextP ctx, VAContextID context, VABufferType type,
                                   unsigned int size, unsigned int num_elements, void *data,
                                   VABufferID *buf_id) {
    ShengDriver *drv = (ShengDriver *)ctx->pDriverData;
    pthread_mutex_lock(&drv->lock);
    int idx = -1;
    for (int i = 1; i < MAX_BUFFERS; i++) {
        if (!drv->buffers[i].in_use) { idx = i; break; }
    }
    if (idx < 0) {
        pthread_mutex_unlock(&drv->lock);
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }
    ShengBuffer *b = &drv->buffers[idx];
    memset(b, 0, sizeof(*b));
    b->in_use = true;
    b->id = (VABufferID)idx;
    b->ctx_id = context;
    b->type = type;
    b->size = size;
    b->num_elements = num_elements ? num_elements : 1;
    b->mapped_fd = -1;

    size_t total = (size_t)size * (size_t)b->num_elements;
    if (type == VAEncCodedBufferType) {
        size_t cap = total > (512 * 1024) ? total : (512 * 1024);
        b->coded_data = (uint8_t *)calloc(1, cap);
        if (!b->coded_data) {
            b->in_use = false;
            pthread_mutex_unlock(&drv->lock);
            return VA_STATUS_ERROR_ALLOCATION_FAILED;
        }
        b->coded_cap = cap;
        b->coded_seg.buf = b->coded_data;
        b->coded_seg.size = 0;
        b->coded_seg.next = NULL;
    } else if (total > 0) {
        b->data = (uint8_t *)calloc(1, total);
        if (!b->data) {
            b->in_use = false;
            pthread_mutex_unlock(&drv->lock);
            return VA_STATUS_ERROR_ALLOCATION_FAILED;
        }
        b->alloc_size = total;
        if (data) memcpy(b->data, data, total);
    }

    *buf_id = b->id;
    sheng_va_trace("CreateBuffer id=%u ctx=%u type=%d sz=%u ne=%u", b->id, context, type, size, b->num_elements);
    pthread_mutex_unlock(&drv->lock);
    return VA_STATUS_SUCCESS;
}

static VAStatus sheng_BufferSetNumElements(VADriverContextP ctx, VABufferID buf_id, unsigned int num_elements) {
    ShengDriver *drv = (ShengDriver *)ctx->pDriverData;
    pthread_mutex_lock(&drv->lock);
    ShengBuffer *b = drv_find_buffer(drv, buf_id);
    if (!b) {
        pthread_mutex_unlock(&drv->lock);
        return VA_STATUS_ERROR_INVALID_BUFFER;
    }
    b->num_elements = num_elements;
    pthread_mutex_unlock(&drv->lock);
    return VA_STATUS_SUCCESS;
}

static VAStatus sheng_MapBuffer2(VADriverContextP ctx, VABufferID buf_id, void **pbuf, uint32_t flags) {
    ShengDriver *drv = (ShengDriver *)ctx->pDriverData;
    pthread_mutex_lock(&drv->lock);
    ShengBuffer *b = drv_find_buffer(drv, buf_id);
    if (!b) {
        pthread_mutex_unlock(&drv->lock);
        return VA_STATUS_ERROR_INVALID_BUFFER;
    }
    if (b->type == VAEncCodedBufferType) {
        b->coded_seg.size = (uint32_t)b->coded_len;
        b->coded_seg.bit_offset = 0;
        b->coded_seg.status = b->coded_keyframe ? 0 : 0;
        b->coded_seg.buf = b->coded_data;
        b->coded_seg.next = NULL;
        *pbuf = &b->coded_seg;
        pthread_mutex_unlock(&drv->lock);
        return VA_STATUS_SUCCESS;
    }
    if (b->is_derived_image) {
        ShengSurface *s = drv_find_surface(drv, b->derived_surface_id);
        if (!s) {
            pthread_mutex_unlock(&drv->lock);
            return VA_STATUS_ERROR_INVALID_SURFACE;
        }
        sync_surface_locked(drv, s);
        if (!surface_ensure_dmabuf(drv, s)) {
            pthread_mutex_unlock(&drv->lock);
            return VA_STATUS_ERROR_ALLOCATION_FAILED;
        }
        if (!b->mapped_ptr) {
            void *p = mmap(NULL, s->dmabuf_size, PROT_READ | PROT_WRITE, MAP_SHARED, s->dmabuf_fd, 0);
            if (p == MAP_FAILED) {
                pthread_mutex_unlock(&drv->lock);
                return VA_STATUS_ERROR_OPERATION_FAILED;
            }
            uint64_t sflags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_RW;
            if (flags == VA_MAPBUFFER_FLAG_READ) sflags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ;
            else if (flags == VA_MAPBUFFER_FLAG_WRITE) sflags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE;
            sheng_dmabuf_sync(s->dmabuf_fd, sflags);
            b->mapped_ptr = p;
            b->mapped_len = s->dmabuf_size;
            b->mapped_fd = s->dmabuf_fd;
        }
        *pbuf = b->mapped_ptr;
        pthread_mutex_unlock(&drv->lock);
        return VA_STATUS_SUCCESS;
    }
    *pbuf = b->data;
    pthread_mutex_unlock(&drv->lock);
    return VA_STATUS_SUCCESS;
}

static VAStatus sheng_MapBuffer(VADriverContextP ctx, VABufferID buf_id, void **pbuf) {
    return sheng_MapBuffer2(ctx, buf_id, pbuf, VA_MAPBUFFER_FLAG_DEFAULT);
}

static VAStatus sheng_UnmapBuffer(VADriverContextP ctx, VABufferID buf_id) {
    ShengDriver *drv = (ShengDriver *)ctx->pDriverData;
    pthread_mutex_lock(&drv->lock);
    ShengBuffer *b = drv_find_buffer(drv, buf_id);
    if (b && b->mapped_ptr) {
        if (b->mapped_fd >= 0) {
            sheng_dmabuf_sync(b->mapped_fd, DMA_BUF_SYNC_END | DMA_BUF_SYNC_RW);
        }
        munmap(b->mapped_ptr, b->mapped_len);
        b->mapped_ptr = NULL;
        b->mapped_len = 0;
        b->mapped_fd = -1;
    }
    pthread_mutex_unlock(&drv->lock);
    return VA_STATUS_SUCCESS;
}

static VAStatus sheng_DestroyBuffer(VADriverContextP ctx, VABufferID buffer_id) {
    ShengDriver *drv = (ShengDriver *)ctx->pDriverData;
    pthread_mutex_lock(&drv->lock);
    ShengBuffer *b = drv_find_buffer(drv, buffer_id);
    if (b) {
        if (b->mapped_ptr) {
            if (b->mapped_fd >= 0) sheng_dmabuf_sync(b->mapped_fd, DMA_BUF_SYNC_END | DMA_BUF_SYNC_RW);
            munmap(b->mapped_ptr, b->mapped_len);
        }
        free(b->data);
        free(b->coded_data);
        memset(b, 0, sizeof(*b));
    }
    pthread_mutex_unlock(&drv->lock);
    return VA_STATUS_SUCCESS;
}

static VAStatus sheng_BufferInfo(VADriverContextP ctx, VABufferID buf_id, VABufferType *type,
                                 unsigned int *size, unsigned int *num_elements) {
    ShengDriver *drv = (ShengDriver *)ctx->pDriverData;
    pthread_mutex_lock(&drv->lock);
    ShengBuffer *b = drv_find_buffer(drv, buf_id);
    if (!b) {
        pthread_mutex_unlock(&drv->lock);
        return VA_STATUS_ERROR_INVALID_BUFFER;
    }
    if (type) *type = b->type;
    if (size) *size = b->size;
    if (num_elements) *num_elements = b->num_elements;
    pthread_mutex_unlock(&drv->lock);
    return VA_STATUS_SUCCESS;
}

static VAStatus sheng_BeginPicture(VADriverContextP ctx, VAContextID context, VASurfaceID render_target) {
    ShengDriver *drv = (ShengDriver *)ctx->pDriverData;
    pthread_mutex_lock(&drv->lock);
    ShengContext *c = drv_find_context(drv, context);
    ShengSurface *s = drv_find_surface(drv, render_target);
    if (!c || !s) {
        pthread_mutex_unlock(&drv->lock);
        return !c ? VA_STATUS_ERROR_INVALID_CONTEXT : VA_STATUS_ERROR_INVALID_SURFACE;
    }
    c->in_picture = true;
    c->cur_target = render_target;
    c->pic_param_buf = VA_INVALID_ID;
    c->iq_matrix_buf = VA_INVALID_ID;
    c->vpp_param_buf = VA_INVALID_ID;
    c->num_slice_param_bufs = 0;
    c->num_slice_data_bufs = 0;
    c->enc_seq_buf = VA_INVALID_ID;
    c->enc_pic_buf = VA_INVALID_ID;
    c->enc_slice_buf = VA_INVALID_ID;
    c->num_enc_misc_bufs = 0;

    if (c->entrypoint == VAEntrypointVLD) {
        /* Recycle any previous V4L2 capture slot held by this target surface */
        if (drv->vk_blit && s->pending_gpu_seq != 0) {
            sheng_vk_blit_wait_seq(drv->vk_blit, s->pending_gpu_seq);
            s->pending_gpu_seq = 0;
        }
        if (s->dec_ctx && s->dec_ctx->dec && s->dmabuf_ino != 0) {
            Iris3Dec *pdec = s->dec_ctx->dec;
            for (int t = 0; t < 20 && pdec->queued_cap_is_direct &&
                            pdec->queued_cap_ino == s->dmabuf_ino; t++) {
                iris3_dec_poll_drain(pdec, 5);
            }
        }
        surface_release_v4l2_slot(s);
        s->dec_ctx = c;
        s->use_order = ++drv->surf_seq;
    }
    sheng_va_trace("BeginPicture ctx=%u target=%u ep=%d", context, render_target, c->entrypoint);
    pthread_mutex_unlock(&drv->lock);
    return VA_STATUS_SUCCESS;
}

static VAStatus sheng_RenderPicture(VADriverContextP ctx, VAContextID context,
                                    VABufferID *buffers, int num_buffers) {
    ShengDriver *drv = (ShengDriver *)ctx->pDriverData;
    pthread_mutex_lock(&drv->lock);
    ShengContext *c = drv_find_context(drv, context);
    if (!c || !c->in_picture) {
        pthread_mutex_unlock(&drv->lock);
        return VA_STATUS_ERROR_INVALID_CONTEXT;
    }

    for (int i = 0; i < num_buffers; i++) {
        ShengBuffer *b = drv_find_buffer(drv, buffers[i]);
        if (!b) continue;
        switch (b->type) {
            case VAPictureParameterBufferType:
                c->pic_param_buf = b->id;
                break;
            case VAIQMatrixBufferType:
                c->iq_matrix_buf = b->id;
                break;
            case VASliceParameterBufferType:
                if (c->num_slice_param_bufs < MAX_PENDING_SLICES)
                    c->slice_param_bufs[c->num_slice_param_bufs++] = b->id;
                break;
            case VASliceDataBufferType:
                if (c->num_slice_data_bufs < MAX_PENDING_SLICES)
                    c->slice_data_bufs[c->num_slice_data_bufs++] = b->id;
                break;
            case VAEncSequenceParameterBufferType:
                c->enc_seq_buf = b->id;
                break;
            case VAEncPictureParameterBufferType:
                c->enc_pic_buf = b->id;
                break;
            case VAEncSliceParameterBufferType:
                c->enc_slice_buf = b->id;
                break;
            case VAEncMiscParameterBufferType:
                if (c->num_enc_misc_bufs < 16)
                    c->enc_misc_bufs[c->num_enc_misc_bufs++] = b->id;
                break;
            case VAProcPipelineParameterBufferType:
                c->vpp_param_buf = b->id;
                break;
            default:
                break;
        }
    }
    pthread_mutex_unlock(&drv->lock);
    return VA_STATUS_SUCCESS;
}

static VAStatus execute_encode_locked(ShengDriver *drv, ShengContext *c, ShengSurface *src_surf) {
    VABufferID coded_buf_id = VA_INVALID_ID;
    bool force_idr = false;
    uint32_t codec_fourcc = va_profile_to_v4l2_codec(c->profile);
    int h264_prof = 1;
    if (c->profile == VAProfileH264ConstrainedBaseline) h264_prof = 0;
    else if (c->profile == VAProfileH264High) h264_prof = 2;

    /* Extract sequence params */
    ShengBuffer *sb = drv_find_buffer(drv, c->enc_seq_buf);
    if (sb && sb->data) {
        if (codec_fourcc == V4L2_PIX_FMT_H264 && sb->alloc_size >= sizeof(VAEncSequenceParameterBufferH264)) {
            const VAEncSequenceParameterBufferH264 *seq = (const VAEncSequenceParameterBufferH264 *)sb->data;
            if (seq->bits_per_second > 0) c->enc_bitrate = seq->bits_per_second;
            if (seq->intra_idr_period > 0) c->enc_gop = seq->intra_idr_period;
            else if (seq->intra_period > 0) c->enc_gop = seq->intra_period;
        } else if (codec_fourcc == V4L2_PIX_FMT_HEVC && sb->alloc_size >= sizeof(VAEncSequenceParameterBufferHEVC)) {
            const VAEncSequenceParameterBufferHEVC *seq = (const VAEncSequenceParameterBufferHEVC *)sb->data;
            if (seq->bits_per_second > 0) c->enc_bitrate = seq->bits_per_second;
            if (seq->intra_idr_period > 0) c->enc_gop = seq->intra_idr_period;
            else if (seq->intra_period > 0) c->enc_gop = seq->intra_period;
        }
    }

    /* Extract misc params (dynamic bitrate / framerate) */
    for (int i = 0; i < c->num_enc_misc_bufs; i++) {
        ShengBuffer *mb = drv_find_buffer(drv, c->enc_misc_bufs[i]);
        if (!mb || !mb->data || mb->alloc_size < sizeof(VAEncMiscParameterBuffer)) continue;
        const VAEncMiscParameterBuffer *hdr = (const VAEncMiscParameterBuffer *)mb->data;
        if (hdr->type == VAEncMiscParameterTypeRateControl &&
            mb->alloc_size >= sizeof(VAEncMiscParameterBuffer) + sizeof(VAEncMiscParameterRateControl)) {
            const VAEncMiscParameterRateControl *rc = (const VAEncMiscParameterRateControl *)hdr->data;
            if (rc->bits_per_second > 0) c->enc_bitrate = rc->bits_per_second;
        } else if (hdr->type == VAEncMiscParameterTypeFrameRate &&
                   mb->alloc_size >= sizeof(VAEncMiscParameterBuffer) + sizeof(VAEncMiscParameterFrameRate)) {
            const VAEncMiscParameterFrameRate *fr = (const VAEncMiscParameterFrameRate *)hdr->data;
            uint32_t num = fr->framerate & 0xffffu;
            uint32_t den = (fr->framerate >> 16) & 0xffffu;
            if (den == 0) den = 1;
            if (num > 0) { c->enc_fps_num = num; c->enc_fps_den = den; }
        }
    }

    /* Extract picture params (coded_buf + IDR flag) */
    ShengBuffer *pb = drv_find_buffer(drv, c->enc_pic_buf);
    if (pb && pb->data) {
        if (codec_fourcc == V4L2_PIX_FMT_H264 && pb->alloc_size >= sizeof(VAEncPictureParameterBufferH264)) {
            const VAEncPictureParameterBufferH264 *pic = (const VAEncPictureParameterBufferH264 *)pb->data;
            coded_buf_id = pic->coded_buf;
            if (pic->pic_fields.bits.idr_pic_flag) force_idr = true;
        } else if (codec_fourcc == V4L2_PIX_FMT_HEVC && pb->alloc_size >= sizeof(VAEncPictureParameterBufferHEVC)) {
            const VAEncPictureParameterBufferHEVC *pic = (const VAEncPictureParameterBufferHEVC *)pb->data;
            coded_buf_id = pic->coded_buf;
            if (pic->pic_fields.bits.idr_pic_flag) force_idr = true;
        }
    }

    ShengBuffer *cb = drv_find_buffer(drv, coded_buf_id);
    if (!cb || cb->type != VAEncCodedBufferType) {
        return VA_STATUS_ERROR_INVALID_BUFFER;
    }

    if (!c->enc) {
        ShengConfig *cfg = drv_find_config(drv, c->config_id);
        int rc_mode = (cfg && (cfg->rc_mode & VA_RC_CBR)) ? 1 : 0;
        c->enc = iris3_enc_create(drv->heap_fd, codec_fourcc, c->width, c->height,
                                  c->enc_bitrate, c->enc_fps_num, c->enc_fps_den,
                                  c->enc_gop, h264_prof, rc_mode);
        if (!c->enc) return VA_STATUS_ERROR_OPERATION_FAILED;
    } else {
        iris3_enc_update_params(c->enc, c->enc_bitrate, c->enc_fps_num, c->enc_fps_den);
    }

    if (!surface_ensure_dmabuf(drv, src_surf)) {
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }

    size_t out_len = 0;
    bool is_key = false;
    int rc = iris3_enc_encode_frame(c->enc, src_surf->dmabuf_fd, src_surf->dmabuf_size,
                                    src_surf->stride, src_surf->uv_offset, force_idr,
                                    cb->coded_data, cb->coded_cap, &out_len, &is_key);
    if (rc < 0) return VA_STATUS_ERROR_OPERATION_FAILED;
    cb->coded_len = out_len;
    cb->coded_keyframe = is_key;
    return VA_STATUS_SUCCESS;
}

static VAStatus sheng_EndPicture(VADriverContextP ctx, VAContextID context) {
    ShengDriver *drv = (ShengDriver *)ctx->pDriverData;
    pthread_mutex_lock(&drv->lock);
    ShengContext *c = drv_find_context(drv, context);
    if (!c || !c->in_picture) {
        pthread_mutex_unlock(&drv->lock);
        return VA_STATUS_ERROR_INVALID_CONTEXT;
    }
    ShengSurface *target = drv_find_surface(drv, c->cur_target);
    if (!target) {
        c->in_picture = false;
        pthread_mutex_unlock(&drv->lock);
        return VA_STATUS_ERROR_INVALID_SURFACE;
    }

    VAStatus st = VA_STATUS_SUCCESS;

    if (c->entrypoint == VAEntrypointEncSlice) {
        sheng_va_trace("EndPicture ENC ctx=%u target=%u", context, c->cur_target);
        st = execute_encode_locked(drv, c, target);
        c->in_picture = false;
        pthread_mutex_unlock(&drv->lock);
        return st;
    }

    if (c->entrypoint == VAEntrypointVideoProc) {
        sheng_va_trace("EndPicture VPP ctx=%u target=%u", context, c->cur_target);
        ShengBuffer *vpb = drv_find_buffer(drv, c->vpp_param_buf);
        if (!vpb || !vpb->data || vpb->alloc_size < sizeof(VAProcPipelineParameterBuffer)) {
            c->in_picture = false;
            pthread_mutex_unlock(&drv->lock);
            return VA_STATUS_ERROR_INVALID_BUFFER;
        }
        const VAProcPipelineParameterBuffer *param = (const VAProcPipelineParameterBuffer *)vpb->data;
        ShengSurface *src = drv_find_surface(drv, param->surface);
        if (!src) {
            c->in_picture = false;
            pthread_mutex_unlock(&drv->lock);
            return VA_STATUS_ERROR_INVALID_SURFACE;
        }
        sync_surface_locked(drv, src);
        /* Implicit fence sync: if src is a DRM_PRIME_2 alias of a pending decode surface, sync it! */
        if (src->dmabuf_ino != 0) {
            for (int i = 1; i < MAX_SURFACES; i++) {
                ShengSurface *ps = &drv->surfaces[i];
                if (ps->in_use && ps != src && ps->dmabuf_ino == src->dmabuf_ino &&
                    ps->submitted_seq > ps->decoded_seq) {
                    sync_surface_locked(drv, ps);
                }
            }
        }
        if (!surface_ensure_dmabuf(drv, src) || !surface_ensure_dmabuf(drv, target)) {
            c->in_picture = false;
            pthread_mutex_unlock(&drv->lock);
            return VA_STATUS_ERROR_ALLOCATION_FAILED;
        }
        bool vok = sheng_vpp_process(src, target, param);
        c->in_picture = false;
        pthread_mutex_unlock(&drv->lock);
        return vok ? VA_STATUS_SUCCESS : VA_STATUS_ERROR_OPERATION_FAILED;
    }

    /* AV1 exact 1:1 DPB path (1-frame deferred refresh_frame_flags resolution) */
    if (c->profile == VAProfileAV1Profile0) {
        ShengBuffer *pb = drv_find_buffer(drv, c->pic_param_buf);
        if (!pb || !pb->data || pb->alloc_size < sizeof(VADecPictureParameterBufferAV1)) {
            c->in_picture = false;
            pthread_mutex_unlock(&drv->lock);
            return VA_STATUS_ERROR_DECODING_ERROR;
        }
        const VADecPictureParameterBufferAV1 *new_pic =
            (const VADecPictureParameterBufferAV1 *)pb->data;

        /* 1. Resolve & commit previous pending AV1 frame using new_pic->ref_frame_map[0..7] */
        if (c->av1.pending.valid) {
            uint8_t exact_refresh = 0;
            uint32_t new_ft = new_pic->pic_info_fields.bits.frame_type;
            bool new_overwrites_all = (new_ft == 0 && new_pic->pic_info_fields.bits.show_frame) ||
                                      (new_ft == 3);
            if (!new_overwrites_all &&
                c->av1.pending.ref_surf != 0 &&
                c->av1.pending.ref_surf != VA_INVALID_SURFACE) {
                for (int j = 0; j < 8; j++) {
                    if (new_pic->ref_frame_map[j] == c->av1.pending.ref_surf) {
                        exact_refresh |= (uint8_t)(1u << j);
                    }
                }
            }
            bool prev_ok = true;
            if (!c->av1.pending.displayed) {
                /* Path A: pipelined / hidden frame -> single submit with exact refresh_flags */
                bool is_same_surf = (c->av1.pending.display_target_id == target->id);
                prev_ok = submit_av1_frame_locked(drv, c, &c->av1.pending, exact_refresh,
                                                  !is_same_surf, true);
            } else if (exact_refresh != 0) {
                /* Path B: was displayed early with refresh=0, now commit exact DPB slot(s) */
                prev_ok = submit_av1_frame_locked(drv, c, &c->av1.pending, exact_refresh,
                                                  false, true);
            }
            c->av1.pending.valid = false;
            c->av1.pending.displayed = false;
            if (!prev_ok) {
                c->in_picture = false;
                pthread_mutex_unlock(&drv->lock);
                return VA_STATUS_ERROR_DECODING_ERROR;
            }
        }

        /* 2. Capture new AV1 frame into pending buffer */
        if (!av1_capture_pending(drv, c, &c->av1.pending)) {
            sheng_va_log("EndPicture AV1 capture failed");
            c->in_picture = false;
            pthread_mutex_unlock(&drv->lock);
            return VA_STATUS_ERROR_DECODING_ERROR;
        }

        uint32_t ft = c->av1.pending.pic.pic_info_fields.bits.frame_type;
        bool known_full_refresh = (ft == 0 && c->av1.pending.pic.pic_info_fields.bits.show_frame) ||
                                  (ft == 3);
        if (known_full_refresh) {
            /* Visible KEY_FRAME or SWITCH_FRAME: refresh_flags is always 0xff -> submit now */
            bool ok_now = submit_av1_frame_locked(drv, c, &c->av1.pending, 0xffu, true, true);
            c->av1.pending.valid = false;
            c->av1.pending.displayed = false;
            c->in_picture = false;
            pthread_mutex_unlock(&drv->lock);
            return ok_now ? VA_STATUS_SUCCESS : VA_STATUS_ERROR_DECODING_ERROR;
        }

        /* Defer non-KEY frame until next vaEndPicture (for exact refresh_flags) or sync_surface */
        target->dec_ctx = c;
        target->submitted_seq = 0;
        target->decoded_seq = 0;
        target->hidden_done = false;
        if (c->av1.pending.display_target_id != target->id) {
            ShengSurface *ds = drv_find_surface(drv, c->av1.pending.display_target_id);
            if (ds) {
                ds->dec_ctx = c;
                ds->submitted_seq = 0;
                ds->decoded_seq = 0;
                ds->hidden_done = false;
            }
        }
        c->in_picture = false;
        pthread_mutex_unlock(&drv->lock);
        return VA_STATUS_SUCCESS;
    }

    /* Decode path (H.264 / HEVC / VP9) */
    bb_reset(&c->bs_buf);
    bool is_hidden = false;
    bool ok = false;
    switch (c->profile) {
        case VAProfileH264ConstrainedBaseline:
        case VAProfileH264Main:
        case VAProfileH264High:
            ok = synth_h264_frame(drv, c, &c->bs_buf);
            break;
        case VAProfileHEVCMain:
        case VAProfileHEVCMain10:
            ok = synth_hevc_frame(drv, c, &c->bs_buf);
            break;
        case VAProfileVP9Profile0:
        case VAProfileVP9Profile2:
            ok = synth_vp9_frame(drv, c, &c->bs_buf, &is_hidden);
            break;
        default:
            ok = false;
            break;
    }

    if (!ok || c->bs_buf.error || c->bs_buf.len == 0) {
        sheng_va_log("EndPicture synth failed profile=%d len=%zu", c->profile, c->bs_buf.len);
        c->in_picture = false;
        pthread_mutex_unlock(&drv->lock);
        return VA_STATUS_ERROR_DECODING_ERROR;
    }

    if (c->dec) {
        bool want_p010 = (target->fourcc == VA_FOURCC_P010 ||
                          target->rt_format == VA_RT_FORMAT_YUV420_10);
        c->dec->pix_fourcc = want_p010 ? V4L2_PIX_FMT_P010 : V4L2_PIX_FMT_NV12;
        if (!is_hidden && c->dec->direct_mode && target->dmabuf_fd < 0) {
            surface_ensure_dmabuf_for_dec(drv, target, c->dec);
        }
    }

    uint32_t seq = 0;
    if (iris3_dec_submit_direct(c->dec, c->bs_buf.data, c->bs_buf.len,
                                target->id, is_hidden,
                                is_hidden ? -1 : target->dmabuf_fd,
                                is_hidden ? 0 : target->dmabuf_ino,
                                is_hidden ? 0 : target->dmabuf_size,
                                is_hidden ? 0 : target->stride,
                                is_hidden ? 0 : target->aligned_h,
                                is_hidden ? 0 : va_fourcc_to_v4l2_pixfmt(target->fourcc),
                                &seq) < 0) {
        c->in_picture = false;
        pthread_mutex_unlock(&drv->lock);
        return VA_STATUS_ERROR_DECODING_ERROR;
    }
    target->submitted_seq = seq;
    if (is_hidden) {
        /* Hidden altref frame may not emit a visible capture frame */
        target->decoded_seq = seq;
        target->hidden_done = true;
    }

    c->in_picture = false;
    pthread_mutex_unlock(&drv->lock);
    return VA_STATUS_SUCCESS;
}

static VAStatus sheng_SyncSurface(VADriverContextP ctx, VASurfaceID render_target) {
    ShengDriver *drv = (ShengDriver *)ctx->pDriverData;
    pthread_mutex_lock(&drv->lock);
    ShengSurface *s = drv_find_surface(drv, render_target);
    VAStatus st = s ? sync_surface_locked(drv, s) : VA_STATUS_ERROR_INVALID_SURFACE;
    pthread_mutex_unlock(&drv->lock);
    return st;
}

static VAStatus sheng_SyncSurface2(VADriverContextP ctx, VASurfaceID surface, uint64_t timeout_ns) {
    (void)timeout_ns;
    return sheng_SyncSurface(ctx, surface);
}

static VAStatus sheng_SyncBuffer(VADriverContextP ctx, VABufferID buf_id, uint64_t timeout_ns) {
    (void)ctx; (void)buf_id; (void)timeout_ns;
    return VA_STATUS_SUCCESS;
}

static VAStatus sheng_QuerySurfaceStatus(VADriverContextP ctx, VASurfaceID render_target,
                                         VASurfaceStatus *status) {
    ShengDriver *drv = (ShengDriver *)ctx->pDriverData;
    pthread_mutex_lock(&drv->lock);
    ShengSurface *s = drv_find_surface(drv, render_target);
    if (!s) {
        pthread_mutex_unlock(&drv->lock);
        return VA_STATUS_ERROR_INVALID_SURFACE;
    }
    if (drv->vk_blit) {
        sheng_vk_blit_poll(drv->vk_blit);
    }
    maybe_flush_av1_pending_locked(drv, s);
    if (s->dec_ctx && s->dec_ctx->dec && s->decoded_seq < s->submitted_seq) {
        iris3_dec_poll_drain(s->dec_ctx->dec, 0);
    }
    *status = (s->submitted_seq == 0 || s->decoded_seq >= s->submitted_seq)
        ? VASurfaceReady : VASurfaceRendering;
    pthread_mutex_unlock(&drv->lock);
    return VA_STATUS_SUCCESS;
}

static VAStatus sheng_ExportSurfaceHandle(VADriverContextP ctx, VASurfaceID surface_id,
                                          uint32_t mem_type, uint32_t flags, void *descriptor) {
    if (mem_type != VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2) {
        return VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE;
    }
    if (!descriptor) return VA_STATUS_ERROR_INVALID_PARAMETER;

    ShengDriver *drv = (ShengDriver *)ctx->pDriverData;
    pthread_mutex_lock(&drv->lock);
    ShengSurface *s = drv_find_surface(drv, surface_id);
    if (!s) {
        pthread_mutex_unlock(&drv->lock);
        return VA_STATUS_ERROR_INVALID_SURFACE;
    }

    sync_surface_locked(drv, s);
    /*
     * Turnip Vulkan ANGLE rejects multi-planar linear DRM_FORMAT_P010 DMA-BUF import
     * (VK_ERROR_FEATURE_NOT_PRESENT). For GPU DRM_PRIME_2 exports of 10-bit surfaces,
     * export linear NV12 and NEON-dither P010->NV12 in-place on decode completion,
     * while CPU vaGetImage/vaDeriveImage consumers still receive exact 10-bit P010.
     */
    const char *keep_p010 = getenv("SHENG_VA_EXPORT_P010");
    if (s->fourcc == VA_FOURCC_P010 && !(keep_p010 && keep_p010[0] == '1')) {
        s->p010_downgraded = true;
        if (s->dmabuf_fd < 0) {
            s->fourcc = VA_FOURCC_NV12;
        } else {
            /* Already decoded into P010 dmabuf -> promote to NV12 dmabuf for GPU export */
            uint32_t nstride = align_up(s->width, 128u);
            uint32_t nah = align_up(s->height, 32u);
            uint32_t nuv = nstride * nah;
            uint32_t nsz = nuv + nstride * (nah / 2u);
            int nfd = sheng_dmabuf_alloc(drv->heap_fd, nsz);
            if (nfd >= 0) {
                uint8_t *sm = (uint8_t *)mmap(NULL, s->dmabuf_size, PROT_READ, MAP_SHARED, s->dmabuf_fd, 0);
                uint8_t *dm = (uint8_t *)mmap(NULL, nsz, PROT_READ | PROT_WRITE, MAP_SHARED, nfd, 0);
                if (sm != MAP_FAILED && dm != MAP_FAILED) {
                    sheng_dmabuf_sync(s->dmabuf_fd, DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ);
                    sheng_dmabuf_sync(nfd, DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE);
                    sheng_p010_to_nv12_planes(sm, s->stride, sm + s->uv_offset,
                                              dm, nstride, dm + nuv,
                                              s->crop_w ? s->crop_w : s->width,
                                              s->crop_h ? s->crop_h : s->height);
                    sheng_dmabuf_sync(nfd, DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE);
                    sheng_dmabuf_sync(s->dmabuf_fd, DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ);
                }
                if (sm != MAP_FAILED) munmap(sm, s->dmabuf_size);
                if (dm != MAP_FAILED) munmap(dm, nsz);
                surface_release_dmabuf(drv, s);
                s->dmabuf_fd = nfd;
                s->dmabuf_ino = fd_get_ino(nfd);
                s->dmabuf_owned = true;
                s->dmabuf_size = nsz;
                s->stride = nstride;
                s->aligned_h = nah;
                s->uv_offset = nuv;
                s->fourcc = VA_FOURCC_NV12;
            }
        }
    }
    if (!surface_ensure_dmabuf(drv, s)) {
        pthread_mutex_unlock(&drv->lock);
        return VA_STATUS_ERROR_OPERATION_FAILED;
    }
    s->exported = true;

    int dup_fd = fcntl(s->dmabuf_fd, F_DUPFD_CLOEXEC, 0);
    if (dup_fd < 0) {
        pthread_mutex_unlock(&drv->lock);
        return VA_STATUS_ERROR_OPERATION_FAILED;
    }

    VADRMPRIMESurfaceDescriptor *desc = (VADRMPRIMESurfaceDescriptor *)descriptor;
    memset(desc, 0, sizeof(*desc));
    if (s->fourcc == VA_FOURCC_BGRA || s->fourcc == VA_FOURCC_ARGB) desc->fourcc = VA_FOURCC_ARGB;
    else if (s->fourcc == VA_FOURCC_BGRX || s->fourcc == VA_FOURCC_XRGB) desc->fourcc = VA_FOURCC_XRGB;
    else if (s->fourcc == VA_FOURCC_RGBA || s->fourcc == VA_FOURCC_ABGR) desc->fourcc = VA_FOURCC_ABGR;
    else if (s->fourcc == VA_FOURCC_RGBX || s->fourcc == VA_FOURCC_XBGR) desc->fourcc = VA_FOURCC_XBGR;
    else desc->fourcc = s->fourcc;
    desc->width = s->crop_w ? s->crop_w : s->width;
    desc->height = s->crop_h ? s->crop_h : s->height;
    desc->num_objects = 1;
    desc->objects[0].fd = dup_fd;
    desc->objects[0].size = s->dmabuf_size;
    desc->objects[0].drm_format_modifier = DRM_FORMAT_MOD_LINEAR;

    bool is_p010 = (s->fourcc == VA_FOURCC_P010);
    if (is_rgb32_va_fourcc(s->fourcc)) {
        desc->num_layers = 1;
        desc->layers[0].drm_format = va_fourcc_to_drm_format(s->fourcc);
        desc->layers[0].num_planes = 1;
        desc->layers[0].object_index[0] = 0;
        desc->layers[0].offset[0] = 0;
        desc->layers[0].pitch[0] = s->stride;
    } else if (flags & VA_EXPORT_SURFACE_SEPARATE_LAYERS) {
        desc->num_layers = 2;
        desc->layers[0].drm_format = is_p010 ? DRM_FORMAT_R16 : DRM_FORMAT_R8;
        desc->layers[0].num_planes = 1;
        desc->layers[0].object_index[0] = 0;
        desc->layers[0].offset[0] = 0;
        desc->layers[0].pitch[0] = s->stride;

        desc->layers[1].drm_format = is_p010 ? DRM_FORMAT_GR1616 : DRM_FORMAT_GR88;
        desc->layers[1].num_planes = 1;
        desc->layers[1].object_index[0] = 0;
        desc->layers[1].offset[0] = s->uv_offset;
        desc->layers[1].pitch[0] = s->stride;
    } else {
        desc->num_layers = 1;
        desc->layers[0].drm_format = is_p010 ? DRM_FORMAT_P010 : DRM_FORMAT_NV12;
        desc->layers[0].num_planes = 2;
        desc->layers[0].object_index[0] = 0;
        desc->layers[0].offset[0] = 0;
        desc->layers[0].pitch[0] = s->stride;
        desc->layers[0].object_index[1] = 0;
        desc->layers[0].offset[1] = s->uv_offset;
        desc->layers[0].pitch[1] = s->stride;
    }

    sheng_va_trace("ExportSurfaceHandle sid=%u mem=%u flags=0x%x -> %ux%u %.4s fd=%d",
                   surface_id, mem_type, flags, desc->width, desc->height, (char *)&desc->fourcc, dup_fd);
    pthread_mutex_unlock(&drv->lock);
    return VA_STATUS_SUCCESS;
}

static VAStatus sheng_QueryImageFormats(VADriverContextP ctx, VAImageFormat *format_list, int *num_formats) {
    (void)ctx;
    int c = 0;
    format_list[c++] = (VAImageFormat){ .fourcc = VA_FOURCC_NV12, .byte_order = VA_LSB_FIRST, .bits_per_pixel = 12 };
    format_list[c++] = (VAImageFormat){ .fourcc = VA_FOURCC_P010, .byte_order = VA_LSB_FIRST, .bits_per_pixel = 24 };
    format_list[c++] = (VAImageFormat){ .fourcc = VA_FOURCC_I420, .byte_order = VA_LSB_FIRST, .bits_per_pixel = 12 };
    format_list[c++] = (VAImageFormat){ .fourcc = VA_FOURCC_BGRX, .byte_order = VA_LSB_FIRST, .bits_per_pixel = 32,
        .depth = 24, .red_mask = 0x00ff0000, .green_mask = 0x0000ff00, .blue_mask = 0x000000ff, .alpha_mask = 0 };
    format_list[c++] = (VAImageFormat){ .fourcc = VA_FOURCC_BGRA, .byte_order = VA_LSB_FIRST, .bits_per_pixel = 32,
        .depth = 32, .red_mask = 0x00ff0000, .green_mask = 0x0000ff00, .blue_mask = 0x000000ff, .alpha_mask = 0xff000000 };
    format_list[c++] = (VAImageFormat){ .fourcc = VA_FOURCC_RGBX, .byte_order = VA_LSB_FIRST, .bits_per_pixel = 32,
        .depth = 24, .red_mask = 0x000000ff, .green_mask = 0x0000ff00, .blue_mask = 0x00ff0000, .alpha_mask = 0 };
    format_list[c++] = (VAImageFormat){ .fourcc = VA_FOURCC_RGBA, .byte_order = VA_LSB_FIRST, .bits_per_pixel = 32,
        .depth = 32, .red_mask = 0x000000ff, .green_mask = 0x0000ff00, .blue_mask = 0x00ff0000, .alpha_mask = 0xff000000 };
    *num_formats = c;
    return VA_STATUS_SUCCESS;
}

static VAStatus sheng_CreateImage(VADriverContextP ctx, VAImageFormat *format, int width, int height, VAImage *image) {
    ShengDriver *drv = (ShengDriver *)ctx->pDriverData;
    uint32_t fourcc = format->fourcc ? format->fourcc : VA_FOURCC_NV12;
    uint32_t stride, ah, uv_off = 0, v_off = 0, uv_stride = 0, total, nplanes;
    if (is_rgb32_va_fourcc(fourcc)) {
        stride = align_up((uint32_t)width * 4u, 64u);
        ah = (uint32_t)height;
        total = stride * ah;
        nplanes = 1;
    } else if (fourcc == VA_FOURCC_I420 || fourcc == VA_FOURCC_YV12) {
        stride = align_up((uint32_t)width, 64u);
        ah = align_up((uint32_t)height, 2u);
        uv_stride = stride / 2u;
        uv_off = stride * ah;
        v_off = uv_off + uv_stride * (ah / 2u);
        total = v_off + uv_stride * (ah / 2u);
        nplanes = 3;
    } else {
        uint32_t bpp = (fourcc == VA_FOURCC_P010) ? 2u : 1u;
        stride = align_up((uint32_t)width * bpp, 64u);
        ah = align_up((uint32_t)height, 2u);
        uv_stride = stride;
        uv_off = stride * ah;
        total = uv_off + stride * (ah / 2u);
        nplanes = 2;
    }

    VABufferID bid = VA_INVALID_ID;
    VAStatus st = sheng_CreateBuffer(ctx, VA_INVALID_ID, VAImageBufferType, total, 1, NULL, &bid);
    if (st != VA_STATUS_SUCCESS) return st;

    pthread_mutex_lock(&drv->lock);
    int idx = -1;
    for (int i = 1; i < MAX_IMAGES; i++) {
        if (!drv->images[i].in_use) { idx = i; break; }
    }
    if (idx < 0) {
        pthread_mutex_unlock(&drv->lock);
        sheng_DestroyBuffer(ctx, bid);
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }
    ShengImage *im = &drv->images[idx];
    memset(im, 0, sizeof(*im));
    im->in_use = true;
    im->id = (VAImageID)idx;
    im->image.image_id = im->id;
    im->image.format = *format;
    im->image.buf = bid;
    im->image.width = (uint16_t)width;
    im->image.height = (uint16_t)height;
    im->image.data_size = total;
    im->image.num_planes = nplanes;
    im->image.pitches[0] = stride;
    im->image.offsets[0] = 0;
    if (nplanes >= 2) {
        im->image.pitches[1] = uv_stride;
        im->image.offsets[1] = uv_off;
    }
    if (nplanes >= 3) {
        im->image.pitches[2] = uv_stride;
        im->image.offsets[2] = v_off;
    }
    *image = im->image;
    sheng_va_trace("CreateImage id=%u %dx%d %.4s", im->id, width, height, (char *)&fourcc);
    pthread_mutex_unlock(&drv->lock);
    return VA_STATUS_SUCCESS;
}

static VAStatus sheng_DeriveImage(VADriverContextP ctx, VASurfaceID surface, VAImage *image) {
    ShengDriver *drv = (ShengDriver *)ctx->pDriverData;
    pthread_mutex_lock(&drv->lock);
    ShengSurface *s = drv_find_surface(drv, surface);
    if (!s) {
        pthread_mutex_unlock(&drv->lock);
        return VA_STATUS_ERROR_INVALID_SURFACE;
    }
    sync_surface_locked(drv, s);
    if (!surface_ensure_dmabuf(drv, s)) {
        pthread_mutex_unlock(&drv->lock);
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }

    int bidx = -1;
    for (int i = 1; i < MAX_BUFFERS; i++) {
        if (!drv->buffers[i].in_use) { bidx = i; break; }
    }
    int iidx = -1;
    for (int i = 1; i < MAX_IMAGES; i++) {
        if (!drv->images[i].in_use) { iidx = i; break; }
    }
    if (bidx < 0 || iidx < 0) {
        pthread_mutex_unlock(&drv->lock);
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }

    ShengBuffer *b = &drv->buffers[bidx];
    memset(b, 0, sizeof(*b));
    b->in_use = true;
    b->id = (VABufferID)bidx;
    b->type = VAImageBufferType;
    b->size = s->dmabuf_size;
    b->num_elements = 1;
    b->is_derived_image = true;
    b->derived_surface_id = s->id;
    b->mapped_fd = -1;

    ShengImage *im = &drv->images[iidx];
    memset(im, 0, sizeof(*im));
    im->in_use = true;
    im->id = (VAImageID)iidx;
    im->derived = true;
    im->derived_surface = s->id;
    im->image.image_id = im->id;
    im->image.format.fourcc = s->fourcc;
    im->image.format.byte_order = VA_LSB_FIRST;
    im->image.buf = b->id;
    im->image.width = (uint16_t)(s->crop_w ? s->crop_w : s->width);
    im->image.height = (uint16_t)(s->crop_h ? s->crop_h : s->height);
    im->image.data_size = s->dmabuf_size;
    if (is_rgb32_va_fourcc(s->fourcc)) {
        im->image.format.bits_per_pixel = 32;
        im->image.num_planes = 1;
        im->image.pitches[0] = s->stride;
        im->image.offsets[0] = 0;
    } else if (s->fourcc == VA_FOURCC_I420 || s->fourcc == VA_FOURCC_YV12) {
        im->image.format.bits_per_pixel = 12;
        im->image.num_planes = 3;
        im->image.pitches[0] = s->stride;
        im->image.pitches[1] = s->stride / 2;
        im->image.pitches[2] = s->stride / 2;
        im->image.offsets[0] = 0;
        im->image.offsets[1] = s->uv_offset;
        im->image.offsets[2] = s->uv_offset + (s->stride / 2) * (s->aligned_h / 2);
    } else {
        im->image.format.bits_per_pixel = (s->fourcc == VA_FOURCC_P010) ? 24 : 12;
        im->image.num_planes = 2;
        im->image.pitches[0] = s->stride;
        im->image.pitches[1] = s->stride;
        im->image.offsets[0] = 0;
        im->image.offsets[1] = s->uv_offset;
    }
    *image = im->image;
    sheng_va_trace("DeriveImage id=%u sid=%u %.4s", im->id, s->id, (char *)&s->fourcc);
    pthread_mutex_unlock(&drv->lock);
    return VA_STATUS_SUCCESS;
}

static VAStatus sheng_DestroyImage(VADriverContextP ctx, VAImageID image_id) {
    ShengDriver *drv = (ShengDriver *)ctx->pDriverData;
    VABufferID bid = VA_INVALID_ID;
    pthread_mutex_lock(&drv->lock);
    ShengImage *im = drv_find_image(drv, image_id);
    if (im) {
        bid = im->image.buf;
        im->in_use = false;
    }
    pthread_mutex_unlock(&drv->lock);
    if (bid != VA_INVALID_ID) sheng_DestroyBuffer(ctx, bid);
    return VA_STATUS_SUCCESS;
}

static VAStatus sheng_GetImage(VADriverContextP ctx, VASurfaceID surface, int x, int y,
                               unsigned int width, unsigned int height, VAImageID image_id) {
    ShengDriver *drv = (ShengDriver *)ctx->pDriverData;
    pthread_mutex_lock(&drv->lock);
    ShengSurface *s = drv_find_surface(drv, surface);
    ShengImage *im = drv_find_image(drv, image_id);
    if (!s || !im) {
        pthread_mutex_unlock(&drv->lock);
        return !s ? VA_STATUS_ERROR_INVALID_SURFACE : VA_STATUS_ERROR_INVALID_IMAGE;
    }
    sync_surface_locked(drv, s);
    ShengBuffer *b = drv_find_buffer(drv, im->image.buf);
    if (!b || !b->data || s->dmabuf_fd < 0) {
        pthread_mutex_unlock(&drv->lock);
        return VA_STATUS_ERROR_OPERATION_FAILED;
    }
    uint8_t *src = (uint8_t *)mmap(NULL, s->dmabuf_size, PROT_READ, MAP_SHARED, s->dmabuf_fd, 0);
    if (src == MAP_FAILED) {
        pthread_mutex_unlock(&drv->lock);
        return VA_STATUS_ERROR_OPERATION_FAILED;
    }
    sheng_dmabuf_sync(s->dmabuf_fd, DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ);
    if (is_rgb32_va_fourcc(s->fourcc)) {
        uint32_t cw = width * 4u;
        for (unsigned int r = 0; r < height; r++) {
            size_t soff = (size_t)(y + (int)r) * s->stride + (size_t)x * 4u;
            size_t doff = im->image.offsets[0] + (size_t)r * im->image.pitches[0];
            if (soff + cw <= s->dmabuf_size && doff + cw <= b->alloc_size)
                memcpy(b->data + doff, src + soff, cw);
        }
    } else {
        uint32_t bpp = (s->fourcc == VA_FOURCC_P010) ? 2u : 1u;
        uint32_t cw = width * bpp;
        for (unsigned int r = 0; r < height; r++) {
            size_t soff = (size_t)(y + (int)r) * s->stride + (size_t)x * bpp;
            size_t doff = im->image.offsets[0] + (size_t)r * im->image.pitches[0];
            if (soff + cw <= s->dmabuf_size && doff + cw <= b->alloc_size)
                memcpy(b->data + doff, src + soff, cw);
        }
        if (im->image.num_planes >= 2) {
            for (unsigned int r = 0; r < (height + 1) / 2; r++) {
                size_t soff = s->uv_offset + (size_t)(y / 2 + (int)r) * s->stride + (size_t)x * bpp;
                size_t doff = im->image.offsets[1] + (size_t)r * im->image.pitches[1];
                if (soff + cw <= s->dmabuf_size && doff + cw <= b->alloc_size)
                    memcpy(b->data + doff, src + soff, cw);
            }
        }
    }
    sheng_dmabuf_sync(s->dmabuf_fd, DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ);
    munmap(src, s->dmabuf_size);
    pthread_mutex_unlock(&drv->lock);
    return VA_STATUS_SUCCESS;
}

static VAStatus sheng_PutImage(VADriverContextP ctx, VASurfaceID surface, VAImageID image_id,
                               int src_x, int src_y, unsigned int src_w, unsigned int src_h,
                               int dst_x, int dst_y, unsigned int dst_w, unsigned int dst_h) {
    (void)dst_w; (void)dst_h;
    ShengDriver *drv = (ShengDriver *)ctx->pDriverData;
    pthread_mutex_lock(&drv->lock);
    ShengSurface *s = drv_find_surface(drv, surface);
    ShengImage *im = drv_find_image(drv, image_id);
    if (!s || !im) {
        pthread_mutex_unlock(&drv->lock);
        return !s ? VA_STATUS_ERROR_INVALID_SURFACE : VA_STATUS_ERROR_INVALID_IMAGE;
    }
    ShengBuffer *b = drv_find_buffer(drv, im->image.buf);
    if (!b || !b->data || !surface_ensure_dmabuf(drv, s)) {
        pthread_mutex_unlock(&drv->lock);
        return VA_STATUS_ERROR_OPERATION_FAILED;
    }
    uint8_t *dst = (uint8_t *)mmap(NULL, s->dmabuf_size, PROT_READ | PROT_WRITE, MAP_SHARED, s->dmabuf_fd, 0);
    if (dst == MAP_FAILED) {
        pthread_mutex_unlock(&drv->lock);
        return VA_STATUS_ERROR_OPERATION_FAILED;
    }
    sheng_dmabuf_sync(s->dmabuf_fd, DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE);
    if (is_rgb32_va_fourcc(s->fourcc)) {
        uint32_t cw = src_w * 4u;
        for (unsigned int r = 0; r < src_h; r++) {
            size_t soff = im->image.offsets[0] + (size_t)(src_y + (int)r) * im->image.pitches[0] + (size_t)src_x * 4u;
            size_t doff = (size_t)(dst_y + (int)r) * s->stride + (size_t)dst_x * 4u;
            if (soff + cw <= b->alloc_size && doff + cw <= s->dmabuf_size)
                memcpy(dst + doff, b->data + soff, cw);
        }
    } else if ((im->image.format.fourcc == VA_FOURCC_I420 || im->image.format.fourcc == VA_FOURCC_YV12) &&
               s->fourcc == VA_FOURCC_NV12 && im->image.num_planes >= 3) {
        bool is_yv12 = (im->image.format.fourcc == VA_FOURCC_YV12);
        for (unsigned int r = 0; r < src_h; r++) {
            size_t soff = im->image.offsets[0] + (size_t)(src_y + (int)r) * im->image.pitches[0] + (size_t)src_x;
            size_t doff = (size_t)(dst_y + (int)r) * s->stride + (size_t)dst_x;
            if (soff + src_w <= b->alloc_size && doff + src_w <= s->dmabuf_size)
                memcpy(dst + doff, b->data + soff, src_w);
        }
        unsigned int uvh = (src_h + 1) / 2;
        unsigned int uvw = (src_w + 1) / 2;
        int u_pl = is_yv12 ? 2 : 1;
        int v_pl = is_yv12 ? 1 : 2;
        for (unsigned int r = 0; r < uvh; r++) {
            size_t su = im->image.offsets[u_pl] + (size_t)(src_y / 2 + (int)r) * im->image.pitches[u_pl] + (size_t)(src_x / 2);
            size_t sv = im->image.offsets[v_pl] + (size_t)(src_y / 2 + (int)r) * im->image.pitches[v_pl] + (size_t)(src_x / 2);
            size_t doff = s->uv_offset + (size_t)(dst_y / 2 + (int)r) * s->stride + (size_t)(dst_x & ~1);
            if (su + uvw <= b->alloc_size && sv + uvw <= b->alloc_size && doff + uvw * 2 <= s->dmabuf_size) {
                const uint8_t *pu = b->data + su;
                const uint8_t *pv = b->data + sv;
                uint8_t *pd = dst + doff;
                for (unsigned int x = 0; x < uvw; x++) {
                    pd[x * 2] = pu[x];
                    pd[x * 2 + 1] = pv[x];
                }
            }
        }
    } else {
        uint32_t bpp = (s->fourcc == VA_FOURCC_P010) ? 2u : 1u;
        uint32_t cw = src_w * bpp;
        for (unsigned int r = 0; r < src_h; r++) {
            size_t soff = im->image.offsets[0] + (size_t)(src_y + (int)r) * im->image.pitches[0] + (size_t)src_x * bpp;
            size_t doff = (size_t)(dst_y + (int)r) * s->stride + (size_t)dst_x * bpp;
            if (soff + cw <= b->alloc_size && doff + cw <= s->dmabuf_size)
                memcpy(dst + doff, b->data + soff, cw);
        }
        if (im->image.num_planes >= 2) {
            for (unsigned int r = 0; r < (src_h + 1) / 2; r++) {
                size_t soff = im->image.offsets[1] + (size_t)(src_y / 2 + (int)r) * im->image.pitches[1] + (size_t)src_x * bpp;
                size_t doff = s->uv_offset + (size_t)(dst_y / 2 + (int)r) * s->stride + (size_t)dst_x * bpp;
                if (soff + cw <= b->alloc_size && doff + cw <= s->dmabuf_size)
                    memcpy(dst + doff, b->data + soff, cw);
            }
        }
    }
    sheng_dmabuf_sync(s->dmabuf_fd, DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE);
    munmap(dst, s->dmabuf_size);
    pthread_mutex_unlock(&drv->lock);
    return VA_STATUS_SUCCESS;
}

static VAStatus sheng_SetImagePalette(VADriverContextP ctx, VAImageID image, unsigned char *palette) {
    (void)ctx; (void)image; (void)palette; return VA_STATUS_ERROR_UNIMPLEMENTED;
}
static VAStatus sheng_QuerySubpictureFormats(VADriverContextP ctx, VAImageFormat *f, unsigned int *fl, unsigned int *n) {
    (void)ctx; (void)f; (void)fl; *n = 0; return VA_STATUS_SUCCESS;
}
static VAStatus sheng_CreateSubpicture(VADriverContextP ctx, VAImageID i, VASubpictureID *s) {
    (void)ctx; (void)i; (void)s; return VA_STATUS_ERROR_UNIMPLEMENTED;
}
static VAStatus sheng_DestroySubpicture(VADriverContextP ctx, VASubpictureID s) {
    (void)ctx; (void)s; return VA_STATUS_SUCCESS;
}
static VAStatus sheng_SetSubpictureImage(VADriverContextP ctx, VASubpictureID s, VAImageID i) {
    (void)ctx; (void)s; (void)i; return VA_STATUS_ERROR_UNIMPLEMENTED;
}
static VAStatus sheng_SetSubpictureChromakey(VADriverContextP ctx, VASubpictureID s, unsigned int a, unsigned int b, unsigned int c) {
    (void)ctx; (void)s; (void)a; (void)b; (void)c; return VA_STATUS_ERROR_UNIMPLEMENTED;
}
static VAStatus sheng_SetSubpictureGlobalAlpha(VADriverContextP ctx, VASubpictureID s, float a) {
    (void)ctx; (void)s; (void)a; return VA_STATUS_ERROR_UNIMPLEMENTED;
}
static VAStatus sheng_AssociateSubpicture(VADriverContextP ctx, VASubpictureID s, VASurfaceID *t, int n,
                                          short sx, short sy, unsigned short sw, unsigned short sh,
                                          short dx, short dy, unsigned short dw, unsigned short dh, unsigned int fl) {
    (void)ctx;(void)s;(void)t;(void)n;(void)sx;(void)sy;(void)sw;(void)sh;(void)dx;(void)dy;(void)dw;(void)dh;(void)fl;
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}
static VAStatus sheng_DeassociateSubpicture(VADriverContextP ctx, VASubpictureID s, VASurfaceID *t, int n) {
    (void)ctx; (void)s; (void)t; (void)n; return VA_STATUS_ERROR_UNIMPLEMENTED;
}
static VAStatus sheng_QueryDisplayAttributes(VADriverContextP ctx, VADisplayAttribute *a, int *n) {
    (void)ctx; (void)a; *n = 0; return VA_STATUS_SUCCESS;
}
static VAStatus sheng_GetDisplayAttributes(VADriverContextP ctx, VADisplayAttribute *a, int n) {
    (void)ctx; (void)a; (void)n; return VA_STATUS_SUCCESS;
}
static VAStatus sheng_SetDisplayAttributes(VADriverContextP ctx, VADisplayAttribute *a, int n) {
    (void)ctx; (void)a; (void)n; return VA_STATUS_SUCCESS;
}

static VAStatus sheng_QueryVideoProcFilters(VADriverContextP ctx, VAContextID context,
                                            VAProcFilterType *filters, unsigned int *num_filters) {
    (void)ctx; (void)context; (void)filters;
    if (num_filters) *num_filters = 0;
    return VA_STATUS_SUCCESS;
}

static VAStatus sheng_QueryVideoProcFilterCaps(VADriverContextP ctx, VAContextID context,
                                               VAProcFilterType type, void *filter_caps,
                                               unsigned int *num_filter_caps) {
    (void)ctx; (void)context; (void)type; (void)filter_caps;
    if (num_filter_caps) *num_filter_caps = 0;
    return VA_STATUS_SUCCESS;
}

static VAStatus sheng_QueryVideoProcPipelineCaps(VADriverContextP ctx, VAContextID context,
                                                 VABufferID *filters, unsigned int num_filters,
                                                 VAProcPipelineCaps *caps) {
    (void)ctx; (void)context; (void)filters; (void)num_filters;
    if (!caps) return VA_STATUS_ERROR_INVALID_PARAMETER;

    static const VAProcColorStandardType kColorStds[] = {
        VAProcColorStandardBT601,
        VAProcColorStandardBT709,
        VAProcColorStandardBT2020,
        VAProcColorStandardExplicit,
        VAProcColorStandardNone,
    };
    static const uint32_t kPixFmts[] = {
        VA_FOURCC_NV12, VA_FOURCC_P010, VA_FOURCC_I420,
        VA_FOURCC_BGRX, VA_FOURCC_BGRA, VA_FOURCC_RGBX, VA_FOURCC_RGBA,
        VA_FOURCC_XRGB, VA_FOURCC_ARGB, VA_FOURCC_XBGR, VA_FOURCC_ABGR,
    };
    uint32_t n_cstd = (uint32_t)(sizeof(kColorStds) / sizeof(kColorStds[0]));
    uint32_t n_fmt = (uint32_t)(sizeof(kPixFmts) / sizeof(kPixFmts[0]));

    caps->pipeline_flags = 0;
    caps->filter_flags = VA_FILTER_SCALING_DEFAULT | VA_FILTER_SCALING_FAST | VA_FILTER_SCALING_HQ | VA_FRAME_PICTURE;
    caps->num_forward_references = 0;
    caps->num_backward_references = 0;
    caps->rotation_flags = 1u << VA_ROTATION_NONE;
    caps->blend_flags = 0;
    caps->mirror_flags = VA_MIRROR_NONE;
    caps->num_additional_outputs = 0;
    caps->min_input_width = 16;
    caps->min_input_height = 16;
    caps->max_input_width = 8192;
    caps->max_input_height = 8192;
    caps->min_output_width = 16;
    caps->min_output_height = 16;
    caps->max_output_width = 8192;
    caps->max_output_height = 8192;

    if (caps->input_color_standards && caps->num_input_color_standards > 0) {
        uint32_t cp = caps->num_input_color_standards < n_cstd ? caps->num_input_color_standards : n_cstd;
        memcpy(caps->input_color_standards, kColorStds, cp * sizeof(VAProcColorStandardType));
    }
    caps->num_input_color_standards = n_cstd;

    if (caps->output_color_standards && caps->num_output_color_standards > 0) {
        uint32_t cp = caps->num_output_color_standards < n_cstd ? caps->num_output_color_standards : n_cstd;
        memcpy(caps->output_color_standards, kColorStds, cp * sizeof(VAProcColorStandardType));
    }
    caps->num_output_color_standards = n_cstd;

    if (caps->input_pixel_format && caps->num_input_pixel_formats > 0) {
        uint32_t cp = caps->num_input_pixel_formats < n_fmt ? caps->num_input_pixel_formats : n_fmt;
        memcpy(caps->input_pixel_format, kPixFmts, cp * sizeof(uint32_t));
    }
    caps->num_input_pixel_formats = n_fmt;

    if (caps->output_pixel_format && caps->num_output_pixel_formats > 0) {
        uint32_t cp = caps->num_output_pixel_formats < n_fmt ? caps->num_output_pixel_formats : n_fmt;
        memcpy(caps->output_pixel_format, kPixFmts, cp * sizeof(uint32_t));
    }
    caps->num_output_pixel_formats = n_fmt;

    return VA_STATUS_SUCCESS;
}

static VAStatus sheng_Terminate(VADriverContextP ctx) {
    ShengDriver *drv = (ShengDriver *)ctx->pDriverData;
    if (!drv) return VA_STATUS_SUCCESS;
    pthread_mutex_lock(&drv->lock);
    for (int i = 1; i < MAX_CONTEXTS; i++) {
        if (drv->contexts[i].in_use) {
            if (drv->contexts[i].dec) iris3_dec_destroy(drv->contexts[i].dec);
            if (drv->contexts[i].enc) iris3_enc_destroy(drv->contexts[i].enc);
            free(drv->contexts[i].enc_bs_tmp);
            bb_free(&drv->contexts[i].bs_buf);
            drv->contexts[i].in_use = false;
        }
    }
    for (int i = 1; i < MAX_SURFACES; i++) {
        if (drv->surfaces[i].in_use) {
            surface_release_dmabuf(drv, &drv->surfaces[i]);
            drv->surfaces[i].in_use = false;
        }
    }
    if (drv->vk_blit) {
        sheng_vk_blit_destroy(drv->vk_blit);
        drv->vk_blit = NULL;
    }
    for (int i = 1; i < MAX_BUFFERS; i++) {
        if (drv->buffers[i].in_use) {
            if (drv->buffers[i].mapped_ptr) munmap(drv->buffers[i].mapped_ptr, drv->buffers[i].mapped_len);
            free(drv->buffers[i].data);
            free(drv->buffers[i].coded_data);
            drv->buffers[i].in_use = false;
        }
    }
    if (drv->heap_fd >= 0) { close(drv->heap_fd); drv->heap_fd = -1; }
    pthread_mutex_unlock(&drv->lock);
    pthread_mutex_destroy(&drv->lock);
    free(drv);
    ctx->pDriverData = NULL;
    return VA_STATUS_SUCCESS;
}

__attribute__((visibility("default")))
VAStatus __vaDriverInit_1_22(VADriverContextP ctx) {
    if (!ctx || !ctx->vtable) return VA_STATUS_ERROR_INVALID_CONTEXT;

    /* Verify hardware VPU & dma_heap are accessible */
    if (access("/dev/video32", R_OK | W_OK) != 0) {
        return VA_STATUS_ERROR_OPERATION_FAILED;
    }
    int heap_fd = open("/dev/dma_heap/system", O_RDONLY | O_CLOEXEC);
    if (heap_fd < 0) {
        return VA_STATUS_ERROR_OPERATION_FAILED;
    }

    ShengDriver *drv = (ShengDriver *)calloc(1, sizeof(*drv));
    if (!drv) {
        close(heap_fd);
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }
    pthread_mutex_init(&drv->lock, NULL);
    drv->heap_fd = heap_fd;
    drv->drm_fd = ctx->drm_state ? ((struct drm_state *)ctx->drm_state)->fd : -1;

    ctx->pDriverData = drv;
    ctx->version_major = VA_MAJOR_VERSION;
    ctx->version_minor = VA_MINOR_VERSION;
    ctx->max_profiles = 20;
    ctx->max_entrypoints = 8;
    ctx->max_attributes = 32;
    ctx->max_image_formats = 8;
    ctx->max_subpic_formats = 1;
    ctx->max_display_attributes = 1;
    ctx->str_vendor = "Mesa Gallium driver 25.0.7 for Qualcomm Iris3 (msm_vidc)";

    if (ctx->vtable_vpp) {
        ctx->vtable_vpp->version = VA_DRIVER_VTABLE_VPP_VERSION;
        ctx->vtable_vpp->vaQueryVideoProcFilters = sheng_QueryVideoProcFilters;
        ctx->vtable_vpp->vaQueryVideoProcFilterCaps = sheng_QueryVideoProcFilterCaps;
        ctx->vtable_vpp->vaQueryVideoProcPipelineCaps = sheng_QueryVideoProcPipelineCaps;
    }

    struct VADriverVTable *v = ctx->vtable;
    v->vaTerminate = sheng_Terminate;
    v->vaQueryConfigProfiles = sheng_QueryConfigProfiles;
    v->vaQueryConfigEntrypoints = sheng_QueryConfigEntrypoints;
    v->vaGetConfigAttributes = sheng_GetConfigAttributes;
    v->vaCreateConfig = sheng_CreateConfig;
    v->vaDestroyConfig = sheng_DestroyConfig;
    v->vaQueryConfigAttributes = sheng_QueryConfigAttributes;
    v->vaCreateSurfaces = sheng_CreateSurfaces;
    v->vaCreateSurfaces2 = sheng_CreateSurfaces2;
    v->vaDestroySurfaces = sheng_DestroySurfaces;
    v->vaCreateContext = sheng_CreateContext;
    v->vaDestroyContext = sheng_DestroyContext;
    v->vaCreateBuffer = sheng_CreateBuffer;
    v->vaBufferSetNumElements = sheng_BufferSetNumElements;
    v->vaMapBuffer = sheng_MapBuffer;
    v->vaMapBuffer2 = sheng_MapBuffer2;
    v->vaUnmapBuffer = sheng_UnmapBuffer;
    v->vaDestroyBuffer = sheng_DestroyBuffer;
    v->vaBufferInfo = sheng_BufferInfo;
    v->vaBeginPicture = sheng_BeginPicture;
    v->vaRenderPicture = sheng_RenderPicture;
    v->vaEndPicture = sheng_EndPicture;
    v->vaSyncSurface = sheng_SyncSurface;
    v->vaSyncSurface2 = sheng_SyncSurface2;
    v->vaSyncBuffer = sheng_SyncBuffer;
    v->vaQuerySurfaceStatus = sheng_QuerySurfaceStatus;
    v->vaQueryImageFormats = sheng_QueryImageFormats;
    v->vaCreateImage = sheng_CreateImage;
    v->vaDeriveImage = sheng_DeriveImage;
    v->vaDestroyImage = sheng_DestroyImage;
    v->vaSetImagePalette = sheng_SetImagePalette;
    v->vaGetImage = sheng_GetImage;
    v->vaPutImage = sheng_PutImage;
    v->vaQuerySubpictureFormats = sheng_QuerySubpictureFormats;
    v->vaCreateSubpicture = sheng_CreateSubpicture;
    v->vaDestroySubpicture = sheng_DestroySubpicture;
    v->vaSetSubpictureImage = sheng_SetSubpictureImage;
    v->vaSetSubpictureChromakey = sheng_SetSubpictureChromakey;
    v->vaSetSubpictureGlobalAlpha = sheng_SetSubpictureGlobalAlpha;
    v->vaAssociateSubpicture = sheng_AssociateSubpicture;
    v->vaDeassociateSubpicture = sheng_DeassociateSubpicture;
    v->vaQueryDisplayAttributes = sheng_QueryDisplayAttributes;
    v->vaGetDisplayAttributes = sheng_GetDisplayAttributes;
    v->vaSetDisplayAttributes = sheng_SetDisplayAttributes;
    v->vaQuerySurfaceAttributes = sheng_QuerySurfaceAttributes;
    v->vaExportSurfaceHandle = sheng_ExportSurfaceHandle;

    sheng_va_log("__vaDriverInit_1_22 initialized (heap_fd=%d drm_fd=%d)", drv->heap_fd, drv->drm_fd);
    return VA_STATUS_SUCCESS;
}
