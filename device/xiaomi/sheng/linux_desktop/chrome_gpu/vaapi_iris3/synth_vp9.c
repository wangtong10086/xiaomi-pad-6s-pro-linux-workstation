#include "vaapi_driver.h"

#include <string.h>

typedef struct {
    bool valid;
    uint8_t profile;
    uint8_t refresh_frame_flags;
} Vp9HdrInfo;

static void vp9_skip_color_config(BitReader *br, uint8_t profile) {
    if (profile >= 2) (void)br_bit(br); /* ten_or_twelve_bit */
    uint32_t cs = br_bits(br, 3);       /* color_space */
    if (cs != 7u) {                     /* != CS_RGB */
        (void)br_bit(br);               /* color_range */
        if (profile == 1 || profile == 3) {
            (void)br_bit(br);           /* subsampling_x */
            (void)br_bit(br);           /* subsampling_y */
            (void)br_bit(br);           /* reserved_zero */
        }
    } else if (profile == 1 || profile == 3) {
        (void)br_bit(br);               /* reserved_zero */
    }
}

/* Parse VP9 Spec 6.2 uncompressed header prefix through refresh_frame_flags */
static Vp9HdrInfo vp9_parse_hidden_meta(const uint8_t *buf, size_t len) {
    Vp9HdrInfo info;
    memset(&info, 0, sizeof(info));
    if (!buf || len < 4) return info;

    BitReader br;
    br_init(&br, buf, len);

    if (br_bits(&br, 2) != 2u) return info; /* frame_marker == 2 */
    uint32_t prof_lo = br_bit(&br);
    uint32_t prof_hi = br_bit(&br);
    uint8_t profile = (uint8_t)((prof_hi << 1) | prof_lo);
    info.profile = profile;
    if (profile == 3) {
        if (br_bit(&br) != 0) return info; /* reserved_zero */
    }
    if (br_bit(&br) != 0) return info; /* show_existing_frame == 1 */

    uint8_t frame_type = (uint8_t)br_bit(&br);
    uint8_t show_frame = (uint8_t)br_bit(&br);
    uint8_t err_resilient = (uint8_t)br_bit(&br);

    if (frame_type == 0) {
        info.refresh_frame_flags = 0xffu;
    } else {
        uint8_t intra_only = (show_frame == 0) ? (uint8_t)br_bit(&br) : 0u;
        if (!err_resilient) (void)br_bits(&br, 2); /* reset_frame_context */
        if (intra_only) {
            if (br_bits(&br, 8) != 0x49u || br_bits(&br, 8) != 0x83u || br_bits(&br, 8) != 0x42u)
                return info;
            if (profile > 0) vp9_skip_color_config(&br, profile);
            info.refresh_frame_flags = (uint8_t)br_bits(&br, 8);
        } else {
            info.refresh_frame_flags = (uint8_t)br_bits(&br, 8);
        }
    }
    if (!br.error) info.valid = true;
    return info;
}

bool synth_vp9_frame(ShengDriver *drv, ShengContext *ctx, ByteBuf *out, bool *is_hidden) {
    if (is_hidden) *is_hidden = false;

    const VADecPictureParameterBufferVP9 *pic = NULL;
    bool hidden = false;
    ShengBuffer *pb = drv_find_buffer(drv, ctx->pic_param_buf);
    if (pb && pb->data && pb->alloc_size >= sizeof(VADecPictureParameterBufferVP9)) {
        pic = (const VADecPictureParameterBufferVP9 *)pb->data;
        hidden = (pic->pic_fields.bits.show_frame == 0);
    }

    if (ctx->num_slice_data_bufs <= 0) return false;

    /* Assemble raw VP9 frame first */
    ByteBuf raw;
    bb_init(&raw, 4096);
    if (ctx->num_slice_param_bufs > 0) {
        int data_idx = 0;
        for (int i = 0; i < ctx->num_slice_param_bufs; i++) {
            ShengBuffer *spb = drv_find_buffer(drv, ctx->slice_param_bufs[i]);
            ShengBuffer *sdb = drv_find_buffer(drv, ctx->slice_data_bufs[data_idx < ctx->num_slice_data_bufs ? data_idx : ctx->num_slice_data_bufs - 1]);
            if (!spb || !spb->data || !sdb || !sdb->data) continue;
            uint32_t ne = spb->num_elements ? spb->num_elements : 1;
            const VASliceParameterBufferVP9 *sps = (const VASliceParameterBufferVP9 *)spb->data;
            for (uint32_t e = 0; e < ne; e++) {
                uint32_t off = sps[e].slice_data_offset;
                uint32_t sz = sps[e].slice_data_size;
                if (off < sdb->alloc_size && sz > 0) {
                    if (off + sz > sdb->alloc_size) sz = (uint32_t)(sdb->alloc_size - off);
                    bb_put_bytes(&raw, sdb->data + off, sz);
                }
            }
            data_idx++;
        }
    } else {
        for (int i = 0; i < ctx->num_slice_data_bufs; i++) {
            ShengBuffer *sdb = drv_find_buffer(drv, ctx->slice_data_bufs[i]);
            if (sdb && sdb->data && sdb->alloc_size > 0) {
                bb_put_bytes(&raw, sdb->data, sdb->alloc_size);
            }
        }
    }

    if (raw.error || raw.len == 0) {
        bb_free(&raw);
        return false;
    }

    size_t start_len = out->len;

    /*
     * For hidden VP9 frames (show_frame == 0), Iris3 must materialize reconstructed pixels
     * into this VASurfaceID so any later show_existing_frame (which skips vaBeginPicture)
     * displays valid pixels.
     *
     * CRITICAL VP9 Spec rule: we MUST NOT flip show_frame 0->1 in the frame header!
     * Changing show_frame=0 to 1 alters `PrevShowFrame` for the following frame, which
     * changes `UsePrevFrameMvs` (VP9 Spec 7.2/8.5), corrupting temporal MV candidates,
     * boolean entropy probability updates (frame_context), and hanging Iris3's BSE!
     *
     * Instead, leave the hidden frame 100% untouched (preserving PrevShowFrame=0 and exact
     * entropy state) and append a 1/2-byte `show_existing_frame(slot)` frame inside a valid
     * VP9 Annex B superframe. `show_existing_frame` outputs the exact reconstructed pixels
     * from `RefFrame[slot]` without modifying `PrevShowFrame`, MV history, or contexts.
     */
    if (hidden) {
        Vp9HdrInfo info = vp9_parse_hidden_meta(raw.data, raw.len);
        uint8_t rff = info.valid ? info.refresh_frame_flags : 0u;
        uint8_t prof = info.valid ? info.profile : (pic ? pic->profile : 0u);
        if (rff != 0) {
            uint8_t slot = 0;
            while (slot < 7 && !(rff & (1u << slot))) slot++;
            uint8_t sef[2];
            size_t sef_len = 1;
            if (prof == 3) {
                sef[0] = (uint8_t)(0xb4u | ((slot >> 1) & 3u));
                sef[1] = (uint8_t)((slot & 1u) << 7);
                sef_len = 2;
            } else {
                uint8_t plo = prof & 1u;
                uint8_t phi = (prof >> 1) & 1u;
                sef[0] = (uint8_t)(0x80u | (plo << 5) | (phi << 4) | 0x08u | (slot & 7u));
            }
            /* VP9 Annex B superframe: [frame0][frame1][marker][le32 sz0][le32 sz1][marker] */
            uint8_t marker = 0xd9u; /* 0xc0 | (3 << 3) [4-byte sizes] | (1) [2 frames - 1] */
            bb_put_bytes(out, raw.data, raw.len);
            bb_put_bytes(out, sef, sef_len);
            bb_put_u8(out, marker);
            bb_put_le32(out, (uint32_t)raw.len);
            bb_put_le32(out, (uint32_t)sef_len);
            bb_put_u8(out, marker);
            hidden = false;
        } else {
            /* Non-reference hidden frame (refresh_frame_flags == 0): pass untouched */
            bb_put_bytes(out, raw.data, raw.len);
        }
    } else {
        bb_put_bytes(out, raw.data, raw.len);
    }

    bb_free(&raw);
    if (is_hidden) *is_hidden = hidden;
    return !out->error && out->len > start_len;
}
