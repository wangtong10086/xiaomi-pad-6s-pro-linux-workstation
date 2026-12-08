#define _GNU_SOURCE
#include "vaapi_driver.h"

#include <arm_neon.h>
#include <linux/dma-buf.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

static inline uint8_t clamp_u8(int v) {
    if (v < 0) return 0;
    if (v > 255) return 255;
    return (uint8_t)v;
}

static bool is_rgb32_fourcc(uint32_t f) {
    return f == VA_FOURCC_BGRA || f == VA_FOURCC_BGRX ||
           f == VA_FOURCC_RGBA || f == VA_FOURCC_RGBX ||
           f == VA_FOURCC_ARGB || f == VA_FOURCC_XRGB ||
           f == VA_FOURCC_ABGR || f == VA_FOURCC_XBGR;
}

/* Color matrix coefficients (scaled by 256, limited-range Y 16..235, UV 16..240) */
typedef struct {
    int16_t y_off;
    int16_t cy;
    int16_t crv;
    int16_t cgu;
    int16_t cgv;
    int16_t cbu;
} YuvMatrix;

static YuvMatrix get_yuv_matrix(VAProcColorStandardType std, bool full_range) {
    if (full_range) {
        if (std == VAProcColorStandardBT601) {
            return (YuvMatrix){ 0, 256, 359, -88, -183, 454 };
        }
        /* BT.709 full range */
        return (YuvMatrix){ 0, 256, 403, -48, -120, 475 };
    }
    if (std == VAProcColorStandardBT601) {
        return (YuvMatrix){ 16, 298, 409, -100, -208, 516 };
    }
    if (std == VAProcColorStandardBT2020) {
        return (YuvMatrix){ 16, 298, 430, -48, -166, 548 };
    }
    /* Default: BT.709 limited range (standard for HD/FHD/4K web video) */
    return (YuvMatrix){ 16, 298, 459, -55, -136, 541 };
}

/* Store 8 RGB32 pixels using NEON vst4_u8 (VA_FOURCC_ARGB/BGRA = DRM_FORMAT_ARGB8888 = [B,G,R,A]) */
static inline void store8_rgb32(uint8_t *dst, uint32_t dst_fourcc,
                                uint8x8_t r, uint8x8_t g, uint8x8_t b) {
    uint8x8_t a = vdup_n_u8(255);
    uint8x8x4_t out;
    if (dst_fourcc == VA_FOURCC_RGBA || dst_fourcc == VA_FOURCC_RGBX ||
        dst_fourcc == VA_FOURCC_ABGR || dst_fourcc == VA_FOURCC_XBGR) {
        /* DRM_FORMAT_ABGR8888 / XBGR8888: memory [R, G, B, A] */
        out.val[0] = r; out.val[1] = g; out.val[2] = b; out.val[3] = a;
    } else {
        /* DRM_FORMAT_ARGB8888 / XRGB8888 (VA_FOURCC_ARGB/XRGB/BGRA/BGRX): memory [B, G, R, A] */
        out.val[0] = b; out.val[1] = g; out.val[2] = r; out.val[3] = a;
    }
    vst4_u8(dst, out);
}

static inline void store1_rgb32(uint8_t *dst, uint32_t dst_fourcc,
                                uint8_t r, uint8_t g, uint8_t b) {
    if (dst_fourcc == VA_FOURCC_RGBA || dst_fourcc == VA_FOURCC_RGBX ||
        dst_fourcc == VA_FOURCC_ABGR || dst_fourcc == VA_FOURCC_XBGR) {
        dst[0] = r; dst[1] = g; dst[2] = b; dst[3] = 255;
    } else {
        dst[0] = b; dst[1] = g; dst[2] = r; dst[3] = 255;
    }
}

/* Fast ARM64 NEON 1:1 NV12 -> RGB32 (BGRA/BGRX/RGBA/RGBX) */
static void nv12_to_rgb32_1to1_neon(const uint8_t *src_y, uint32_t src_stride,
                                    const uint8_t *src_uv,
                                    uint8_t *dst, uint32_t dst_stride, uint32_t dst_fourcc,
                                    uint32_t w, uint32_t h, YuvMatrix m) {
    int16x8_t vy_off = vdupq_n_s16(m.y_off);
    int16x8_t vuv_off = vdupq_n_s16(128);
    int16x8_t vcy = vdupq_n_s16(m.cy);
    int16x8_t vcrv = vdupq_n_s16(m.crv);
    int16x8_t vcgu = vdupq_n_s16(m.cgu);
    int16x8_t vcgv = vdupq_n_s16(m.cgv);
    int16x8_t vcbu = vdupq_n_s16(m.cbu);
    int32x4_t vhalf = vdupq_n_s32(128);

    for (uint32_t y = 0; y < h; y++) {
        const uint8_t *py = src_y + (size_t)y * src_stride;
        const uint8_t *puv = src_uv + (size_t)(y >> 1) * src_stride;
        uint8_t *pd = dst + (size_t)y * dst_stride;

        uint32_t x = 0;
        for (; x + 8 <= w; x += 8) {
            uint8x8_t y8 = vld1_u8(py + x);
            /* Load 4 UV pairs (= 8 bytes) and duplicate each for 8 pixels */
            uint8x8_t uv_raw = vld1_u8(puv + x);
            uint8x8x2_t uv_uzp = vuzp_u8(uv_raw, uv_raw);
            /* uv_uzp.val[0] = [u0,u1,u2,u3, u0,u1,u2,u3] -> zip low half for [u0,u0,u1,u1,u2,u2,u3,u3] */
            uint8x8_t u8 = vzip_u8(uv_uzp.val[0], uv_uzp.val[0]).val[0];
            uint8x8_t v8 = vzip_u8(uv_uzp.val[1], uv_uzp.val[1]).val[0];

            int16x8_t y16 = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(y8)), vy_off);
            int16x8_t u16 = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(u8)), vuv_off);
            int16x8_t v16 = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(v8)), vuv_off);

            /* Low 4 pixels */
            int32x4_t y_lo = vmlal_s16(vhalf, vget_low_s16(y16), vget_low_s16(vcy));
            int32x4_t r_lo = vmlal_s16(y_lo, vget_low_s16(v16), vget_low_s16(vcrv));
            int32x4_t g_lo = vmlal_s16(vmlal_s16(y_lo, vget_low_s16(u16), vget_low_s16(vcgu)),
                                       vget_low_s16(v16), vget_low_s16(vcgv));
            int32x4_t b_lo = vmlal_s16(y_lo, vget_low_s16(u16), vget_low_s16(vcbu));

            /* High 4 pixels */
            int32x4_t y_hi = vmlal_s16(vhalf, vget_high_s16(y16), vget_high_s16(vcy));
            int32x4_t r_hi = vmlal_s16(y_hi, vget_high_s16(v16), vget_high_s16(vcrv));
            int32x4_t g_hi = vmlal_s16(vmlal_s16(y_hi, vget_high_s16(u16), vget_high_s16(vcgu)),
                                       vget_high_s16(v16), vget_high_s16(vcgv));
            int32x4_t b_hi = vmlal_s16(y_hi, vget_high_s16(u16), vget_high_s16(vcbu));

            int16x8_t r16 = vcombine_s16(vshrn_n_s32(r_lo, 8), vshrn_n_s32(r_hi, 8));
            int16x8_t g16 = vcombine_s16(vshrn_n_s32(g_lo, 8), vshrn_n_s32(g_hi, 8));
            int16x8_t b16 = vcombine_s16(vshrn_n_s32(b_lo, 8), vshrn_n_s32(b_hi, 8));

            store8_rgb32(pd + (size_t)x * 4, dst_fourcc,
                         vqmovun_s16(r16), vqmovun_s16(g16), vqmovun_s16(b16));
        }
        for (; x < w; x++) {
            int yv = (int)py[x] - m.y_off;
            int uv_idx = (int)(x & ~1u);
            int u = (int)puv[uv_idx] - 128;
            int v = (int)puv[uv_idx + 1] - 128;
            int base = yv * m.cy + 128;
            uint8_t r = clamp_u8((base + v * m.crv) >> 8);
            uint8_t g = clamp_u8((base + u * m.cgu + v * m.cgv) >> 8);
            uint8_t b = clamp_u8((base + u * m.cbu) >> 8);
            store1_rgb32(pd + (size_t)x * 4, dst_fourcc, r, g, b);
        }
    }
}

/* Fast ARM64 NEON 1:1 P010 -> RGB32 (drops bottom 8 bits cleanly to 8-bit YUV then converts) */
static void p010_to_rgb32_1to1_neon(const uint8_t *src_y, uint32_t src_stride,
                                    const uint8_t *src_uv,
                                    uint8_t *dst, uint32_t dst_stride, uint32_t dst_fourcc,
                                    uint32_t w, uint32_t h, YuvMatrix m) {
    int16x8_t vy_off = vdupq_n_s16(m.y_off);
    int16x8_t vuv_off = vdupq_n_s16(128);
    int16x8_t vcy = vdupq_n_s16(m.cy);
    int16x8_t vcrv = vdupq_n_s16(m.crv);
    int16x8_t vcgu = vdupq_n_s16(m.cgu);
    int16x8_t vcgv = vdupq_n_s16(m.cgv);
    int16x8_t vcbu = vdupq_n_s16(m.cbu);
    int32x4_t vhalf = vdupq_n_s32(128);

    for (uint32_t y = 0; y < h; y++) {
        const uint16_t *py = (const uint16_t *)(src_y + (size_t)y * src_stride);
        const uint16_t *puv = (const uint16_t *)(src_uv + (size_t)(y >> 1) * src_stride);
        uint8_t *pd = dst + (size_t)y * dst_stride;

        uint32_t x = 0;
        for (; x + 8 <= w; x += 8) {
            uint8x8_t y8 = vshrn_n_u16(vld1q_u16(py + x), 8);
            uint8x8_t uv_raw = vshrn_n_u16(vld1q_u16(puv + x), 8);
            uint8x8x2_t uv_uzp = vuzp_u8(uv_raw, uv_raw);
            uint8x8_t u8 = vzip_u8(uv_uzp.val[0], uv_uzp.val[0]).val[0];
            uint8x8_t v8 = vzip_u8(uv_uzp.val[1], uv_uzp.val[1]).val[0];

            int16x8_t y16 = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(y8)), vy_off);
            int16x8_t u16 = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(u8)), vuv_off);
            int16x8_t v16 = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(v8)), vuv_off);

            int32x4_t y_lo = vmlal_s16(vhalf, vget_low_s16(y16), vget_low_s16(vcy));
            int32x4_t r_lo = vmlal_s16(y_lo, vget_low_s16(v16), vget_low_s16(vcrv));
            int32x4_t g_lo = vmlal_s16(vmlal_s16(y_lo, vget_low_s16(u16), vget_low_s16(vcgu)),
                                       vget_low_s16(v16), vget_low_s16(vcgv));
            int32x4_t b_lo = vmlal_s16(y_lo, vget_low_s16(u16), vget_low_s16(vcbu));

            int32x4_t y_hi = vmlal_s16(vhalf, vget_high_s16(y16), vget_high_s16(vcy));
            int32x4_t r_hi = vmlal_s16(y_hi, vget_high_s16(v16), vget_high_s16(vcrv));
            int32x4_t g_hi = vmlal_s16(vmlal_s16(y_hi, vget_high_s16(u16), vget_high_s16(vcgu)),
                                       vget_high_s16(v16), vget_high_s16(vcgv));
            int32x4_t b_hi = vmlal_s16(y_hi, vget_high_s16(u16), vget_high_s16(vcbu));

            int16x8_t r16 = vcombine_s16(vshrn_n_s32(r_lo, 8), vshrn_n_s32(r_hi, 8));
            int16x8_t g16 = vcombine_s16(vshrn_n_s32(g_lo, 8), vshrn_n_s32(g_hi, 8));
            int16x8_t b16 = vcombine_s16(vshrn_n_s32(b_lo, 8), vshrn_n_s32(b_hi, 8));

            store8_rgb32(pd + (size_t)x * 4, dst_fourcc,
                         vqmovun_s16(r16), vqmovun_s16(g16), vqmovun_s16(b16));
        }
        for (; x < w; x++) {
            int yv = (int)(py[x] >> 8) - m.y_off;
            int uv_idx = (int)(x & ~1u);
            int u = (int)(puv[uv_idx] >> 8) - 128;
            int v = (int)(puv[uv_idx + 1] >> 8) - 128;
            int base = yv * m.cy + 128;
            store1_rgb32(pd + (size_t)x * 4, dst_fourcc,
                         clamp_u8((base + v * m.crv) >> 8),
                         clamp_u8((base + u * m.cgu + v * m.cgv) >> 8),
                         clamp_u8((base + u * m.cbu) >> 8));
        }
    }
}

/* Generic scaled/cropped NV12 or P010 -> RGB32 */
static void yuv_to_rgb32_scaled(const uint8_t *src_y, uint32_t src_stride,
                                const uint8_t *src_uv, bool src_p010,
                                uint32_t sx, uint32_t sy, uint32_t sw, uint32_t sh,
                                uint8_t *dst, uint32_t dst_stride, uint32_t dst_fourcc,
                                uint32_t dx, uint32_t dy, uint32_t dw, uint32_t dh,
                                YuvMatrix m) {
    if (dw == 0 || dh == 0 || sw == 0 || sh == 0) return;
    uint32_t step_x = (uint32_t)(((uint64_t)sw << 16) / dw);
    uint32_t step_y = (uint32_t)(((uint64_t)sh << 16) / dh);
    for (uint32_t y = 0; y < dh; y++) {
        uint32_t ry = sy + (uint32_t)(((uint64_t)y * step_y) >> 16);
        uint8_t *pd = dst + (size_t)(dy + y) * dst_stride + (size_t)dx * 4;
        uint32_t acc_x = 0;
        if (!src_p010) {
            const uint8_t *py = src_y + (size_t)ry * src_stride;
            const uint8_t *puv = src_uv + (size_t)(ry >> 1) * src_stride;
            for (uint32_t x = 0; x < dw; x++, acc_x += step_x) {
                uint32_t rx = sx + (acc_x >> 16);
                int yv = (int)py[rx] - m.y_off;
                uint32_t uvi = rx & ~1u;
                int u = (int)puv[uvi] - 128;
                int v = (int)puv[uvi + 1] - 128;
                int base = yv * m.cy + 128;
                store1_rgb32(pd + (size_t)x * 4, dst_fourcc,
                             clamp_u8((base + v * m.crv) >> 8),
                             clamp_u8((base + u * m.cgu + v * m.cgv) >> 8),
                             clamp_u8((base + u * m.cbu) >> 8));
            }
        } else {
            const uint16_t *py = (const uint16_t *)(src_y + (size_t)ry * src_stride);
            const uint16_t *puv = (const uint16_t *)(src_uv + (size_t)(ry >> 1) * src_stride);
            for (uint32_t x = 0; x < dw; x++, acc_x += step_x) {
                uint32_t rx = sx + (acc_x >> 16);
                int yv = (int)(py[rx] >> 8) - m.y_off;
                uint32_t uvi = rx & ~1u;
                int u = (int)(puv[uvi] >> 8) - 128;
                int v = (int)(puv[uvi + 1] >> 8) - 128;
                int base = yv * m.cy + 128;
                store1_rgb32(pd + (size_t)x * 4, dst_fourcc,
                             clamp_u8((base + v * m.crv) >> 8),
                             clamp_u8((base + u * m.cgu + v * m.cgv) >> 8),
                             clamp_u8((base + u * m.cbu) >> 8));
            }
        }
    }
}

/* NV12 -> NV12 blit/crop/pad/scale (edge-clamped padding when dst_h > dh, e.g. 640x360 -> 640x368) */
static void nv12_to_nv12(const uint8_t *src_y, uint32_t src_stride, const uint8_t *src_uv,
                         uint32_t sx, uint32_t sy, uint32_t sw, uint32_t sh,
                         uint8_t *dst_y, uint32_t dst_stride, uint8_t *dst_uv,
                         uint32_t dst_w, uint32_t dst_h,
                         uint32_t dx, uint32_t dy, uint32_t dw, uint32_t dh) {
    if (sw == 0 || sh == 0 || dw == 0 || dh == 0) return;

    if (sw == dw && sh == dh && (sx & 1u) == 0 && (sy & 1u) == 0 && (dx & 1u) == 0 && (dy & 1u) == 0) {
        for (uint32_t y = 0; y < dh; y++) {
            memcpy(dst_y + (size_t)(dy + y) * dst_stride + dx,
                   src_y + (size_t)(sy + y) * src_stride + sx, dw);
        }
        uint32_t uvh = (dh + 1) / 2;
        for (uint32_t y = 0; y < uvh; y++) {
            memcpy(dst_uv + (size_t)(dy / 2 + y) * dst_stride + dx,
                   src_uv + (size_t)(sy / 2 + y) * src_stride + sx, dw);
        }
    } else {
        uint32_t step_x = (uint32_t)(((uint64_t)sw << 16) / dw);
        uint32_t step_y = (uint32_t)(((uint64_t)sh << 16) / dh);
        for (uint32_t y = 0; y < dh; y++) {
            uint32_t ry = sy + (uint32_t)(((uint64_t)y * step_y) >> 16);
            const uint8_t *py = src_y + (size_t)ry * src_stride;
            uint8_t *pdy = dst_y + (size_t)(dy + y) * dst_stride + dx;
            uint32_t ax = 0;
            for (uint32_t x = 0; x < dw; x++, ax += step_x) {
                pdy[x] = py[sx + (ax >> 16)];
            }
        }
        uint32_t uvh = (dh + 1) / 2;
        uint32_t uvw = (dw + 1) / 2;
        for (uint32_t y = 0; y < uvh; y++) {
            uint32_t ry = (sy + (uint32_t)(((uint64_t)(y * 2) * step_y) >> 16)) >> 1;
            const uint8_t *puv = src_uv + (size_t)ry * src_stride;
            uint8_t *pduv = dst_uv + (size_t)(dy / 2 + y) * dst_stride + (dx & ~1u);
            uint32_t ax = 0;
            for (uint32_t x = 0; x < uvw; x++, ax += step_x * 2) {
                uint32_t rx = (sx + (ax >> 16)) & ~1u;
                pduv[x * 2] = puv[rx];
                pduv[x * 2 + 1] = puv[rx + 1];
            }
        }
    }

    /* Replicate bottom edge rows if padded (e.g., 360 -> 368 macroblock alignment) */
    if (dy + dh < dst_h && dh > 0) {
        const uint8_t *last_y = dst_y + (size_t)(dy + dh - 1) * dst_stride;
        for (uint32_t y = dy + dh; y < dst_h; y++) {
            memcpy(dst_y + (size_t)y * dst_stride, last_y, dst_w);
        }
        uint32_t last_uv_row = (dy + dh + 1) / 2 - 1;
        const uint8_t *last_uv = dst_uv + (size_t)last_uv_row * dst_stride;
        for (uint32_t y = last_uv_row + 1; y < (dst_h + 1) / 2; y++) {
            memcpy(dst_uv + (size_t)y * dst_stride, last_uv, dst_w);
        }
    }
}

/* P010 -> NV12 (8-bit tone/bit-depth drop) */
static void p010_to_nv12(const uint8_t *src_y, uint32_t src_stride, const uint8_t *src_uv,
                         uint32_t sx, uint32_t sy, uint32_t sw, uint32_t sh,
                         uint8_t *dst_y, uint32_t dst_stride, uint8_t *dst_uv,
                         uint32_t dx, uint32_t dy, uint32_t dw, uint32_t dh) {
    uint32_t step_x = (uint32_t)(((uint64_t)sw << 16) / (dw ? dw : 1));
    uint32_t step_y = (uint32_t)(((uint64_t)sh << 16) / (dh ? dh : 1));
    for (uint32_t y = 0; y < dh; y++) {
        uint32_t ry = sy + (uint32_t)(((uint64_t)y * step_y) >> 16);
        const uint16_t *py = (const uint16_t *)(src_y + (size_t)ry * src_stride);
        uint8_t *pdy = dst_y + (size_t)(dy + y) * dst_stride + dx;
        if (sw == dw && sx == 0) {
            uint32_t x = 0;
            for (; x + 8 <= dw; x += 8) {
                vst1_u8(pdy + x, vshrn_n_u16(vld1q_u16(py + x), 8));
            }
            for (; x < dw; x++) pdy[x] = (uint8_t)(py[x] >> 8);
        } else {
            uint32_t ax = 0;
            for (uint32_t x = 0; x < dw; x++, ax += step_x) {
                pdy[x] = (uint8_t)(py[sx + (ax >> 16)] >> 8);
            }
        }
    }
    uint32_t uvh = (dh + 1) / 2;
    uint32_t uvw = (dw + 1) / 2;
    for (uint32_t y = 0; y < uvh; y++) {
        uint32_t ry = (sy + (uint32_t)(((uint64_t)(y * 2) * step_y) >> 16)) >> 1;
        const uint16_t *puv = (const uint16_t *)(src_uv + (size_t)ry * src_stride);
        uint8_t *pduv = dst_uv + (size_t)(dy / 2 + y) * dst_stride + (dx & ~1u);
        uint32_t ax = 0;
        for (uint32_t x = 0; x < uvw; x++, ax += step_x * 2) {
            uint32_t rx = (sx + (ax >> 16)) & ~1u;
            pduv[x * 2] = (uint8_t)(puv[rx] >> 8);
            pduv[x * 2 + 1] = (uint8_t)(puv[rx + 1] >> 8);
        }
    }
}

/* RGB32 -> NV12 (for Canvas / RGBA VideoFrame -> HW encoder) */
static void rgb32_to_nv12(const uint8_t *src, uint32_t src_stride, uint32_t src_fourcc,
                          uint32_t sx, uint32_t sy, uint32_t sw, uint32_t sh,
                          uint8_t *dst_y, uint32_t dst_stride, uint8_t *dst_uv,
                          uint32_t dx, uint32_t dy, uint32_t dw, uint32_t dh) {
    int r_idx = 2, g_idx = 1, b_idx = 0;
    if (src_fourcc == VA_FOURCC_RGBA || src_fourcc == VA_FOURCC_RGBX ||
        src_fourcc == VA_FOURCC_ABGR || src_fourcc == VA_FOURCC_XBGR) {
        r_idx = 0; g_idx = 1; b_idx = 2;
    }
    uint32_t step_x = (uint32_t)(((uint64_t)sw << 16) / (dw ? dw : 1));
    uint32_t step_y = (uint32_t)(((uint64_t)sh << 16) / (dh ? dh : 1));
    for (uint32_t y = 0; y < dh; y++) {
        uint32_t ry = sy + (uint32_t)(((uint64_t)y * step_y) >> 16);
        const uint8_t *ps = src + (size_t)ry * src_stride;
        uint8_t *pdy = dst_y + (size_t)(dy + y) * dst_stride + dx;
        uint8_t *pduv = ((y & 1u) == 0) ? (dst_uv + (size_t)((dy + y) >> 1) * dst_stride + (dx & ~1u)) : NULL;
        uint32_t ax = 0;
        for (uint32_t x = 0; x < dw; x++, ax += step_x) {
            const uint8_t *px = ps + (size_t)(sx + (ax >> 16)) * 4;
            int r = px[r_idx], g = px[g_idx], b = px[b_idx];
            /* BT.709 limited range */
            pdy[x] = clamp_u8(((47 * r + 157 * g + 16 * b + 128) >> 8) + 16);
            if (pduv && (x & 1u) == 0) {
                pduv[x]     = clamp_u8(((-26 * r - 87 * g + 112 * b + 128) >> 8) + 128);
                pduv[x + 1] = clamp_u8(((112 * r - 102 * g - 10 * b + 128) >> 8) + 128);
            }
        }
    }
}

/* I420 / YV12 -> NV12 */
static void i420_to_nv12(const uint8_t *src, uint32_t src_stride, uint32_t u_off, uint32_t v_off,
                         uint32_t uv_stride, bool is_yv12,
                         uint32_t sx, uint32_t sy, uint32_t sw, uint32_t sh,
                         uint8_t *dst_y, uint32_t dst_stride, uint8_t *dst_uv,
                         uint32_t dx, uint32_t dy, uint32_t dw, uint32_t dh) {
    const uint8_t *su = src + (is_yv12 ? v_off : u_off);
    const uint8_t *sv = src + (is_yv12 ? u_off : v_off);
    uint32_t cw = sw < dw ? sw : dw;
    uint32_t ch = sh < dh ? sh : dh;
    for (uint32_t y = 0; y < ch; y++) {
        memcpy(dst_y + (size_t)(dy + y) * dst_stride + dx,
               src + (size_t)(sy + y) * src_stride + sx, cw);
    }
    uint32_t uvh = (ch + 1) / 2;
    uint32_t uvw = (cw + 1) / 2;
    for (uint32_t y = 0; y < uvh; y++) {
        const uint8_t *pu = su + (size_t)(sy / 2 + y) * uv_stride + sx / 2;
        const uint8_t *pv = sv + (size_t)(sy / 2 + y) * uv_stride + sx / 2;
        uint8_t *pd = dst_uv + (size_t)(dy / 2 + y) * dst_stride + (dx & ~1u);
        uint32_t x = 0;
        for (; x + 8 <= uvw; x += 8) {
            uint8x8x2_t uv = {{ vld1_u8(pu + x), vld1_u8(pv + x) }};
            vst2_u8(pd + x * 2, uv);
        }
        for (; x < uvw; x++) {
            pd[x * 2] = pu[x];
            pd[x * 2 + 1] = pv[x];
        }
    }
}

/* Fast ARM64 NEON 1:1 P010 -> NV12 (high 8 bits of each 16-bit sample) */
void sheng_p010_to_nv12_planes(const uint8_t *src_y, uint32_t src_stride, const uint8_t *src_uv,
                               uint8_t *dst_y, uint32_t dst_stride, uint8_t *dst_uv,
                               uint32_t w, uint32_t h) {
    for (uint32_t y = 0; y < h; y++) {
        const uint16_t *py = (const uint16_t *)(src_y + (size_t)y * src_stride);
        uint8_t *pd = dst_y + (size_t)y * dst_stride;
        uint32_t x = 0;
        for (; x + 16 <= w; x += 16) {
            uint8x8_t lo = vshrn_n_u16(vld1q_u16(py + x), 8);
            uint8x8_t hi = vshrn_n_u16(vld1q_u16(py + x + 8), 8);
            vst1q_u8(pd + x, vcombine_u8(lo, hi));
        }
        for (; x + 8 <= w; x += 8) {
            vst1_u8(pd + x, vshrn_n_u16(vld1q_u16(py + x), 8));
        }
        for (; x < w; x++) pd[x] = (uint8_t)(py[x] >> 8);
    }
    uint32_t uvh = (h + 1) / 2;
    uint32_t uvw_bytes = (w + 1) & ~1u;
    for (uint32_t y = 0; y < uvh; y++) {
        const uint16_t *puv = (const uint16_t *)(src_uv + (size_t)y * src_stride);
        uint8_t *pd = dst_uv + (size_t)y * dst_stride;
        uint32_t x = 0;
        for (; x + 16 <= uvw_bytes; x += 16) {
            uint8x8_t lo = vshrn_n_u16(vld1q_u16(puv + x), 8);
            uint8x8_t hi = vshrn_n_u16(vld1q_u16(puv + x + 8), 8);
            vst1q_u8(pd + x, vcombine_u8(lo, hi));
        }
        for (; x + 8 <= uvw_bytes; x += 8) {
            vst1_u8(pd + x, vshrn_n_u16(vld1q_u16(puv + x), 8));
        }
        for (; x < uvw_bytes; x++) pd[x] = (uint8_t)(puv[x] >> 8);
    }
}

bool sheng_vpp_process(ShengSurface *src, ShengSurface *dst,
                       const VAProcPipelineParameterBuffer *param) {
    if (!src || !dst || src->dmabuf_fd < 0 || dst->dmabuf_fd < 0) return false;
    if (src->dmabuf_size == 0 || dst->dmabuf_size == 0) return false;

    uint32_t src_w = src->crop_w ? src->crop_w : src->width;
    uint32_t src_h = src->crop_h ? src->crop_h : src->height;
    uint32_t dst_w = dst->width;
    uint32_t dst_h = dst->height;

    uint32_t sx = 0, sy = 0, sw = src_w, sh = src_h;
    if (param && param->surface_region) {
        sx = param->surface_region->x >= 0 ? (uint32_t)param->surface_region->x : 0;
        sy = param->surface_region->y >= 0 ? (uint32_t)param->surface_region->y : 0;
        if (param->surface_region->width > 0) sw = param->surface_region->width;
        if (param->surface_region->height > 0) sh = param->surface_region->height;
    }
    if (sx >= src->width) sx = 0;
    if (sy >= src->height) sy = 0;
    if (sx + sw > src->width) sw = src->width - sx;
    if (sy + sh > src->height) sh = src->height - sy;

    uint32_t dx = 0, dy = 0, dw = dst_w, dh = dst_h;
    if (param && param->output_region) {
        dx = param->output_region->x >= 0 ? (uint32_t)param->output_region->x : 0;
        dy = param->output_region->y >= 0 ? (uint32_t)param->output_region->y : 0;
        if (param->output_region->width > 0) dw = param->output_region->width;
        if (param->output_region->height > 0) dh = param->output_region->height;
    }
    if (dx >= dst_w) dx = 0;
    if (dy >= dst_h) dy = 0;
    if (dx + dw > dst_w) dw = dst_w - dx;
    if (dy + dh > dst_h) dh = dst_h - dy;

    uint8_t *src_map = (uint8_t *)mmap(NULL, src->dmabuf_size, PROT_READ, MAP_SHARED, src->dmabuf_fd, 0);
    if (src_map == MAP_FAILED) return false;
    uint8_t *dst_map = (src->dmabuf_fd == dst->dmabuf_fd)
        ? src_map
        : (uint8_t *)mmap(NULL, dst->dmabuf_size, PROT_READ | PROT_WRITE, MAP_SHARED, dst->dmabuf_fd, 0);
    if (dst_map == MAP_FAILED) {
        munmap(src_map, src->dmabuf_size);
        return false;
    }

    sheng_dmabuf_sync(src->dmabuf_fd, DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ);
    if (dst->dmabuf_fd != src->dmabuf_fd) {
        sheng_dmabuf_sync(dst->dmabuf_fd, DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE);
    }

    bool full_range = false;
    VAProcColorStandardType cstd = VAProcColorStandardBT709;
    if (param) {
        cstd = param->surface_color_standard;
        if (param->input_color_properties.color_range == VA_SOURCE_RANGE_FULL) full_range = true;
        if (cstd == VAProcColorStandardExplicit) {
            uint8_t prim = param->input_color_properties.colour_primaries;
            if (prim == 5 || prim == 6) cstd = VAProcColorStandardBT601;
            else if (prim == 9) cstd = VAProcColorStandardBT2020;
            else cstd = VAProcColorStandardBT709;
        }
    }
    YuvMatrix mat = get_yuv_matrix(cstd, full_range);

    bool ok = true;
    uint32_t sf = src->fourcc;
    uint32_t df = dst->fourcc;

    if ((sf == VA_FOURCC_NV12 || sf == VA_FOURCC_P010) && is_rgb32_fourcc(df)) {
        const uint8_t *sy_ptr = src_map;
        const uint8_t *suv_ptr = src_map + src->uv_offset;
        if (sx == 0 && sy == 0 && dx == 0 && dy == 0 && sw == dw && sh == dh) {
            if (sf == VA_FOURCC_NV12) {
                nv12_to_rgb32_1to1_neon(sy_ptr, src->stride, suv_ptr,
                                        dst_map, dst->stride, df, dw, dh, mat);
            } else {
                p010_to_rgb32_1to1_neon(sy_ptr, src->stride, suv_ptr,
                                        dst_map, dst->stride, df, dw, dh, mat);
            }
        } else {
            yuv_to_rgb32_scaled(sy_ptr, src->stride, suv_ptr, sf == VA_FOURCC_P010,
                                sx, sy, sw, sh, dst_map, dst->stride, df, dx, dy, dw, dh, mat);
        }
    } else if (sf == VA_FOURCC_NV12 && df == VA_FOURCC_NV12) {
        nv12_to_nv12(src_map, src->stride, src_map + src->uv_offset, sx, sy, sw, sh,
                     dst_map, dst->stride, dst_map + dst->uv_offset, dst_w, dst_h, dx, dy, dw, dh);
    } else if (sf == VA_FOURCC_P010 && df == VA_FOURCC_NV12) {
        p010_to_nv12(src_map, src->stride, src_map + src->uv_offset, sx, sy, sw, sh,
                     dst_map, dst->stride, dst_map + dst->uv_offset, dx, dy, dw, dh);
    } else if (is_rgb32_fourcc(sf) && df == VA_FOURCC_NV12) {
        rgb32_to_nv12(src_map, src->stride, sf, sx, sy, sw, sh,
                      dst_map, dst->stride, dst_map + dst->uv_offset, dx, dy, dw, dh);
    } else if ((sf == VA_FOURCC_I420 || sf == VA_FOURCC_YV12) && df == VA_FOURCC_NV12) {
        uint32_t uvs = src->stride / 2;
        uint32_t u_off = src->uv_offset;
        uint32_t v_off = u_off + uvs * ((src->aligned_h ? src->aligned_h : src->height) / 2);
        i420_to_nv12(src_map, src->stride, u_off, v_off, uvs, sf == VA_FOURCC_YV12,
                     sx, sy, sw, sh, dst_map, dst->stride, dst_map + dst->uv_offset, dx, dy, dw, dh);
    } else if (is_rgb32_fourcc(sf) && is_rgb32_fourcc(df)) {
        uint32_t cw = (sw < dw ? sw : dw) * 4;
        uint32_t ch = sh < dh ? sh : dh;
        for (uint32_t y = 0; y < ch; y++) {
            memcpy(dst_map + (size_t)(dy + y) * dst->stride + (size_t)dx * 4,
                   src_map + (size_t)(sy + y) * src->stride + (size_t)sx * 4, cw);
        }
    } else {
        sheng_va_log("VPP unsupported conversion %.4s -> %.4s", (char *)&sf, (char *)&df);
        ok = false;
    }

    if (dst->dmabuf_fd != src->dmabuf_fd) {
        sheng_dmabuf_sync(dst->dmabuf_fd, DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE);
        munmap(dst_map, dst->dmabuf_size);
    }
    sheng_dmabuf_sync(src->dmabuf_fd, DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ);
    munmap(src_map, src->dmabuf_size);

    dst->crop_w = dw;
    dst->crop_h = dh;
    return ok;
}
