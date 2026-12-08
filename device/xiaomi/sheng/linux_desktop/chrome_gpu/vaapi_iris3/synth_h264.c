#include "vaapi_driver.h"

#include <string.h>

static const uint8_t kZigZag4x4[16] = {
    0,  1,  4,  8,
    5,  2,  3,  6,
    9, 12, 13, 10,
    7, 11, 14, 15,
};

static const uint8_t kZigZag8x8[64] = {
     0,  1,  8, 16,  9,  2,  3, 10,
    17, 24, 32, 25, 18, 11,  4,  5,
    12, 19, 26, 33, 40, 48, 41, 34,
    27, 20, 13,  6,  7, 14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36,
    29, 22, 15, 23, 30, 37, 44, 51,
    58, 59, 52, 45, 38, 31, 39, 46,
    53, 60, 61, 54, 47, 55, 62, 63,
};

static bool iq_is_flat16(const VAIQMatrixBufferH264 *iq) {
    if (!iq) return true;
    for (int i = 0; i < 6; i++)
        for (int j = 0; j < 16; j++)
            if (iq->ScalingList4x4[i][j] != 16) return false;
    for (int i = 0; i < 2; i++)
        for (int j = 0; j < 64; j++)
            if (iq->ScalingList8x8[i][j] != 16) return false;
    return true;
}

static void write_h264_scaling_list(BitWriter *bw, const uint8_t *raster, const uint8_t *zz, int size) {
    int last_scale = 8;
    int next_scale = 8;
    for (int j = 0; j < size; j++) {
        if (next_scale != 0) {
            int target = raster[zz[j]];
            if (target == 0) target = 16;
            int delta = target - last_scale;
            if (delta < -128) delta += 256;
            if (delta > 127) delta -= 256;
            bw_se(bw, delta);
            next_scale = (last_scale + delta + 256) % 256;
        }
        last_scale = (next_scale == 0) ? last_scale : next_scale;
    }
}

/* Parse pps_id and num_ref_idx_active_override_flag from raw slice NAL unit */
static void parse_h264_slice_meta(const VAPictureParameterBufferH264 *pic,
                                  const uint8_t *nal, size_t nal_len,
                                  uint8_t *out_nal_type, uint32_t *out_pps_id,
                                  bool *out_ref_override, uint32_t *out_slice_type) {
    *out_nal_type = 1;
    *out_pps_id = 0;
    *out_ref_override = true;
    *out_slice_type = 0;
    if (!nal || nal_len < 2) return;

    *out_nal_type = nal[0] & 0x1fu;
    uint8_t rbsp[64];
    size_t rlen = nal_to_rbsp(nal + 1, nal_len - 1 > 64 ? 64 : nal_len - 1, rbsp, sizeof(rbsp));
    BitReader br;
    br_init(&br, rbsp, rlen);

    (void)br_ue(&br); /* first_mb_in_slice */
    uint32_t st = br_ue(&br);
    *out_slice_type = st % 5u;
    *out_pps_id = br_ue(&br);
    if (*out_pps_id > 255) *out_pps_id = 0;

    if (pic->seq_fields.bits.residual_colour_transform_flag) {
        (void)br_bits(&br, 2); /* colour_plane_id */
    }
    (void)br_bits(&br, pic->seq_fields.bits.log2_max_frame_num_minus4 + 4);
    uint32_t field_pic = 0;
    if (!pic->seq_fields.bits.frame_mbs_only_flag) {
        field_pic = br_bit(&br);
        if (field_pic) (void)br_bit(&br); /* bottom_field_flag */
    }
    if (*out_nal_type == 5) {
        (void)br_ue(&br); /* idr_pic_id */
    }
    if (pic->seq_fields.bits.pic_order_cnt_type == 0) {
        (void)br_bits(&br, pic->seq_fields.bits.log2_max_pic_order_cnt_lsb_minus4 + 4);
        if (pic->pic_fields.bits.pic_order_present_flag && !field_pic) {
            (void)br_se(&br);
        }
    } else if (pic->seq_fields.bits.pic_order_cnt_type == 1 &&
               !pic->seq_fields.bits.delta_pic_order_always_zero_flag) {
        (void)br_se(&br);
        if (pic->pic_fields.bits.pic_order_present_flag && !field_pic) {
            (void)br_se(&br);
        }
    }
    if (pic->pic_fields.bits.redundant_pic_cnt_present_flag) {
        (void)br_ue(&br);
    }
    if (*out_slice_type == 1) { /* B slice */
        (void)br_bit(&br); /* direct_spatial_mv_pred_flag */
    }
    if (*out_slice_type == 0 || *out_slice_type == 1 || *out_slice_type == 3) {
        *out_ref_override = (br_bit(&br) != 0);
    }
}

static void emit_h264_sps(ShengDriver *drv, ShengContext *ctx, const VAPictureParameterBufferH264 *pic,
                          uint8_t profile_idc, ByteBuf *out) {
    BitWriter bw;
    bw_init(&bw, 128);

    uint8_t constraint = 0;
    if (profile_idc == 66) constraint = 0xc0; /* constraint_set0 + constraint_set1 (Constrained Baseline) */

    uint32_t mbs_w = (uint32_t)pic->picture_width_in_mbs_minus1 + 1u;
    uint32_t mbs_h = (uint32_t)pic->picture_height_in_mbs_minus1 + 1u;
    uint8_t level_idc = (mbs_w * mbs_h > 36864u) ? 60u : 51u;

    bw_bits(&bw, 8, profile_idc);
    bw_bits(&bw, 8, constraint);
    bw_bits(&bw, 8, level_idc);
    bw_ue(&bw, 0); /* seq_parameter_set_id = 0 */

    if (profile_idc == 100 || profile_idc == 110 || profile_idc == 122 || profile_idc == 244) {
        uint32_t cfi = pic->seq_fields.bits.chroma_format_idc;
        bw_ue(&bw, cfi);
        if (cfi == 3) bw_bit(&bw, pic->seq_fields.bits.residual_colour_transform_flag);
        bw_ue(&bw, pic->bit_depth_luma_minus8);
        bw_ue(&bw, pic->bit_depth_chroma_minus8);
        bw_bit(&bw, 0); /* qpprime_y_zero_transform_bypass_flag */
        bw_bit(&bw, 0); /* seq_scaling_matrix_present_flag (sent in PPS if custom) */
    }

    bw_ue(&bw, pic->seq_fields.bits.log2_max_frame_num_minus4);
    bw_ue(&bw, pic->seq_fields.bits.pic_order_cnt_type);
    if (pic->seq_fields.bits.pic_order_cnt_type == 0) {
        bw_ue(&bw, pic->seq_fields.bits.log2_max_pic_order_cnt_lsb_minus4);
    } else if (pic->seq_fields.bits.pic_order_cnt_type == 1) {
        bw_bit(&bw, pic->seq_fields.bits.delta_pic_order_always_zero_flag);
        bw_se(&bw, 0); /* offset_for_non_ref_pic */
        bw_se(&bw, 0); /* offset_for_top_to_bottom_field */
        bw_ue(&bw, 0); /* num_ref_frames_in_pic_order_cnt_cycle */
    }

    uint32_t max_refs = pic->num_ref_frames;
    if (max_refs > 16) max_refs = 16;
    bw_ue(&bw, max_refs);
    bw_bit(&bw, pic->seq_fields.bits.gaps_in_frame_num_value_allowed_flag);

    uint32_t map_units_h = pic->seq_fields.bits.frame_mbs_only_flag
        ? mbs_h : ((mbs_h + 1u) / 2u);
    bw_ue(&bw, mbs_w - 1u);
    bw_ue(&bw, map_units_h - 1u);
    bw_bit(&bw, pic->seq_fields.bits.frame_mbs_only_flag);
    if (!pic->seq_fields.bits.frame_mbs_only_flag) {
        bw_bit(&bw, pic->seq_fields.bits.mb_adaptive_frame_field_flag);
    }
    bw_bit(&bw, pic->seq_fields.bits.direct_8x8_inference_flag);

    uint32_t coded_w = mbs_w * 16u;
    uint32_t coded_h = mbs_h * 16u;
    ShengSurface *tgt = drv_find_surface(drv, ctx->cur_target);
    uint32_t disp_w = (tgt && tgt->width > 0) ? tgt->width : ctx->width;
    uint32_t disp_h = (tgt && tgt->height > 0) ? tgt->height : ctx->height;
    uint32_t crop_r = (disp_w > 0 && disp_w < coded_w && (coded_w - disp_w) < 16u)
        ? ((coded_w - disp_w) / 2u) : 0u;
    uint32_t crop_b = (disp_h > 0 && disp_h < coded_h && (coded_h - disp_h) < 16u)
        ? ((coded_h - disp_h) / (pic->seq_fields.bits.frame_mbs_only_flag ? 2u : 4u)) : 0u;
    if (crop_r > 0 || crop_b > 0) {
        bw_bit(&bw, 1);
        bw_ue(&bw, 0);
        bw_ue(&bw, crop_r);
        bw_ue(&bw, 0);
        bw_ue(&bw, crop_b);
    } else {
        bw_bit(&bw, 0);
    }

    bw_bit(&bw, 0); /* vui_parameters_present_flag */
    bw_rbsp_trailing(&bw);

    uint8_t hdr = 0x67; /* nal_ref_idc=3, nal_unit_type=7 (SPS) */
    bb_put_annexb_nal(out, &hdr, 1, bw.buf.data, bw.buf.len);
    bw_free(&bw);
}

static void emit_h264_pps(const VAPictureParameterBufferH264 *pic,
                          const VAIQMatrixBufferH264 *iq,
                          uint8_t profile_idc, uint32_t pps_id,
                          uint32_t l0_def, uint32_t l1_def, ByteBuf *out) {
    BitWriter bw;
    bw_init(&bw, 256);

    bw_ue(&bw, pps_id);
    bw_ue(&bw, 0); /* seq_parameter_set_id = 0 */
    bw_bit(&bw, pic->pic_fields.bits.entropy_coding_mode_flag);
    bw_bit(&bw, pic->pic_fields.bits.pic_order_present_flag);
    bw_ue(&bw, 0); /* num_slice_groups_minus1 */
    bw_ue(&bw, l0_def);
    bw_ue(&bw, l1_def);
    bw_bit(&bw, pic->pic_fields.bits.weighted_pred_flag);
    bw_bits(&bw, 2, pic->pic_fields.bits.weighted_bipred_idc);
    bw_se(&bw, pic->pic_init_qp_minus26);
    bw_se(&bw, pic->pic_init_qs_minus26);
    bw_se(&bw, pic->chroma_qp_index_offset);
    bw_bit(&bw, pic->pic_fields.bits.deblocking_filter_control_present_flag);
    bw_bit(&bw, pic->pic_fields.bits.constrained_intra_pred_flag);
    bw_bit(&bw, pic->pic_fields.bits.redundant_pic_cnt_present_flag);

    bool custom_iq = (iq != NULL && !iq_is_flat16(iq));
    bool need_ext = (profile_idc >= 100) &&
                    (pic->pic_fields.bits.transform_8x8_mode_flag ||
                     pic->second_chroma_qp_index_offset != pic->chroma_qp_index_offset ||
                     custom_iq);
    if (need_ext) {
        bw_bit(&bw, pic->pic_fields.bits.transform_8x8_mode_flag);
        bw_bit(&bw, custom_iq ? 1u : 0u);
        if (custom_iq) {
            int nlists = 6 + (pic->pic_fields.bits.transform_8x8_mode_flag ? 2 : 0);
            for (int i = 0; i < nlists; i++) {
                bw_bit(&bw, 1);
                if (i < 6) write_h264_scaling_list(&bw, iq->ScalingList4x4[i], kZigZag4x4, 16);
                else write_h264_scaling_list(&bw, iq->ScalingList8x8[i - 6], kZigZag8x8, 64);
            }
        }
        bw_se(&bw, pic->second_chroma_qp_index_offset);
    }

    bw_rbsp_trailing(&bw);

    uint8_t hdr = 0x68; /* nal_ref_idc=3, nal_unit_type=8 (PPS) */
    bb_put_annexb_nal(out, &hdr, 1, bw.buf.data, bw.buf.len);
    bw_free(&bw);
}

bool synth_h264_frame(ShengDriver *drv, ShengContext *ctx, ByteBuf *out) {
    ShengBuffer *pb = drv_find_buffer(drv, ctx->pic_param_buf);
    if (!pb || !pb->data || pb->alloc_size < sizeof(VAPictureParameterBufferH264)) return false;
    if (ctx->num_slice_param_bufs <= 0 || ctx->num_slice_data_bufs <= 0) return false;

    const VAPictureParameterBufferH264 *pic = (const VAPictureParameterBufferH264 *)pb->data;
    const VAIQMatrixBufferH264 *iq = NULL;
    ShengBuffer *iqb = drv_find_buffer(drv, ctx->iq_matrix_buf);
    if (iqb && iqb->data && iqb->alloc_size >= sizeof(VAIQMatrixBufferH264)) {
        iq = (const VAIQMatrixBufferH264 *)iqb->data;
    }

    /* Inspect first slice to obtain exact pps_id, nal_unit_type, and default ref counts */
    ShengBuffer *spb0 = drv_find_buffer(drv, ctx->slice_param_bufs[0]);
    ShengBuffer *sdb0 = drv_find_buffer(drv, ctx->slice_data_bufs[0]);
    if (!spb0 || !spb0->data || !sdb0 || !sdb0->data) return false;
    const VASliceParameterBufferH264 *sp0 = (const VASliceParameterBufferH264 *)spb0->data;

    size_t s0_off = sp0->slice_data_offset;
    size_t s0_sz = sp0->slice_data_size;
    if (s0_off >= sdb0->alloc_size || s0_sz == 0) return false;
    if (s0_off + s0_sz > sdb0->alloc_size) s0_sz = sdb0->alloc_size - s0_off;
    size_t nal0_len = s0_sz;
    const uint8_t *nal0 = skip_start_code(sdb0->data + s0_off, &nal0_len);

    uint8_t nal_type = 1;
    uint32_t pps_id = 0;
    bool ref_override = true;
    uint32_t slice_type = 0;
    parse_h264_slice_meta(pic, nal0, nal0_len, &nal_type, &pps_id, &ref_override, &slice_type);

    uint32_t l0_def = ctx->h264.pps_sent ? ctx->h264.last_l0_def : 0;
    uint32_t l1_def = ctx->h264.pps_sent ? ctx->h264.last_l1_def : 0;
    if (!ref_override) {
        if (slice_type == 0 || slice_type == 1 || slice_type == 3)
            l0_def = sp0->num_ref_idx_l0_active_minus1;
        if (slice_type == 1)
            l1_def = sp0->num_ref_idx_l1_active_minus1;
    } else if (!ctx->h264.pps_sent) {
        l0_def = sp0->num_ref_idx_l0_active_minus1;
        l1_def = sp0->num_ref_idx_l1_active_minus1;
    }

    uint8_t profile_idc = 100;
    if (ctx->profile == VAProfileH264ConstrainedBaseline &&
        !pic->pic_fields.bits.entropy_coding_mode_flag &&
        !pic->pic_fields.bits.transform_8x8_mode_flag &&
        iq_is_flat16(iq)) {
        profile_idc = 66;
    } else if (ctx->profile == VAProfileH264Main &&
               !pic->pic_fields.bits.transform_8x8_mode_flag &&
               pic->second_chroma_qp_index_offset == pic->chroma_qp_index_offset &&
               iq_is_flat16(iq)) {
        profile_idc = 77;
    }

    /* Key for detecting SPS/PPS changes */
    uint8_t sps_key[32];
    memset(sps_key, 0, sizeof(sps_key));
    sps_key[0] = profile_idc;
    sps_key[1] = pic->num_ref_frames;
    sps_key[2] = pic->bit_depth_luma_minus8;
    sps_key[3] = pic->bit_depth_chroma_minus8;
    memcpy(sps_key + 4, &pic->picture_width_in_mbs_minus1, 2);
    memcpy(sps_key + 6, &pic->picture_height_in_mbs_minus1, 2);
    memcpy(sps_key + 8, &pic->seq_fields.value, 4);

    uint8_t pps_key[32];
    memset(pps_key, 0, sizeof(pps_key));
    pps_key[0] = (uint8_t)pps_id;
    pps_key[1] = (uint8_t)l0_def;
    pps_key[2] = (uint8_t)l1_def;
    pps_key[3] = (uint8_t)pic->pic_init_qp_minus26;
    pps_key[4] = (uint8_t)pic->pic_init_qs_minus26;
    pps_key[5] = (uint8_t)pic->chroma_qp_index_offset;
    pps_key[6] = (uint8_t)pic->second_chroma_qp_index_offset;
    uint32_t pfields = pic->pic_fields.value & ~(1u << 10); /* ignore reference_pic_flag */
    memcpy(pps_key + 8, &pfields, 4);
    pps_key[12] = iq_is_flat16(iq) ? 0 : 1;

    bool emit_sps = !ctx->h264.sps_sent || nal_type == 5 ||
                    memcmp(ctx->h264.last_sps_key, sps_key, sizeof(sps_key)) != 0;
    bool emit_pps = emit_sps || !ctx->h264.pps_sent ||
                    memcmp(ctx->h264.last_pps_key, pps_key, sizeof(pps_key)) != 0;

    if (emit_sps) {
        emit_h264_sps(drv, ctx, pic, profile_idc, out);
        memcpy(ctx->h264.last_sps_key, sps_key, sizeof(sps_key));
        ctx->h264.sps_sent = true;
    }
    if (emit_pps) {
        emit_h264_pps(pic, iq, profile_idc, pps_id, l0_def, l1_def, out);
        memcpy(ctx->h264.last_pps_key, pps_key, sizeof(pps_key));
        ctx->h264.pps_sent = true;
        ctx->h264.last_pps_id = pps_id;
        ctx->h264.last_l0_def = l0_def;
        ctx->h264.last_l1_def = l1_def;
    }

    /* Emit every slice NAL unit */
    static const uint8_t sc[4] = {0, 0, 0, 1};
    for (int i = 0; i < ctx->num_slice_param_bufs; i++) {
        ShengBuffer *spb = drv_find_buffer(drv, ctx->slice_param_bufs[i]);
        int di = (i < ctx->num_slice_data_bufs) ? i : (ctx->num_slice_data_bufs - 1);
        ShengBuffer *sdb = drv_find_buffer(drv, ctx->slice_data_bufs[di]);
        if (!spb || !spb->data || !sdb || !sdb->data) continue;

        uint32_t ne = spb->num_elements ? spb->num_elements : 1;
        const VASliceParameterBufferH264 *sps = (const VASliceParameterBufferH264 *)spb->data;
        for (uint32_t e = 0; e < ne; e++) {
            uint32_t off = sps[e].slice_data_offset;
            uint32_t sz = sps[e].slice_data_size;
            if (off >= sdb->alloc_size || sz == 0) continue;
            if (off + sz > sdb->alloc_size) sz = (uint32_t)(sdb->alloc_size - off);
            size_t nlen = sz;
            const uint8_t *nal = skip_start_code(sdb->data + off, &nlen);
            if (nlen > 0) {
                bb_put_bytes(out, sc, 4);
                bb_put_bytes(out, nal, nlen);
            }
        }
    }

    return !out->error && out->len > 0;
}
