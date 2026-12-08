#include "vaapi_driver.h"

#include <stdlib.h>
#include <string.h>

static void write_hevc_ptl(BitWriter *bw, uint8_t profile_idc, uint8_t level_idc) {
    bw_bits(bw, 2, 0); /* general_profile_space */
    bw_bit(bw, 0);     /* general_tier_flag */
    bw_bits(bw, 5, profile_idc);
    uint32_t compat = 1u << (31 - profile_idc);
    if (profile_idc == 2) compat |= (1u << (31 - 1));
    bw_bits(bw, 32, compat);
    bw_bit(bw, 1); /* general_progressive_source_flag */
    bw_bit(bw, 0); /* general_interlaced_source_flag */
    bw_bit(bw, 1); /* general_non_packed_constraint_flag */
    bw_bit(bw, 1); /* general_frame_only_constraint_flag */
    bw_bits(bw, 44, 0); /* general_reserved_zero_44bits */
    bw_bits(bw, 8, level_idc);
}

static void emit_hevc_vps(const VAPictureParameterBufferHEVC *pic,
                          uint8_t profile_idc, uint8_t level_idc, ByteBuf *out) {
    BitWriter bw;
    bw_init(&bw, 128);

    bw_bits(&bw, 4, 0); /* vps_video_parameter_set_id */
    bw_bit(&bw, 1);     /* vps_base_layer_internal_flag */
    bw_bit(&bw, 1);     /* vps_base_layer_available_flag */
    bw_bits(&bw, 6, 0); /* vps_max_layers_minus1 */
    bw_bits(&bw, 3, 0); /* vps_max_sub_layers_minus1 */
    bw_bit(&bw, 1);     /* vps_temporal_id_nesting_flag */
    bw_bits(&bw, 16, 0xffff);
    write_hevc_ptl(&bw, profile_idc, level_idc);
    bw_bit(&bw, 1); /* vps_sub_layer_ordering_info_present_flag */
    uint32_t dpb = pic->sps_max_dec_pic_buffering_minus1;
    if (dpb < 1) dpb = 1;
    bw_ue(&bw, dpb);
    bw_ue(&bw, 0); /* vps_max_num_reorder_pics[0] = 0 for decode-order emission */
    bw_ue(&bw, 0); /* vps_max_latency_increase_plus1[0] */
    bw_bits(&bw, 6, 0); /* vps_max_layer_id */
    bw_ue(&bw, 0);      /* vps_num_layer_sets_minus1 */
    bw_bit(&bw, 0);     /* vps_timing_info_present_flag */
    bw_bit(&bw, 0);     /* vps_extension_flag */
    bw_rbsp_trailing(&bw);

    uint8_t hdr[2] = { (32u << 1), 0x01 }; /* VPS_NUT = 32 */
    bb_put_annexb_nal(out, hdr, 2, bw.buf.data, bw.buf.len);
    bw_free(&bw);
}

static void emit_hevc_sps(ShengDriver *drv, ShengContext *ctx, const VAPictureParameterBufferHEVC *pic,
                          uint8_t profile_idc, uint8_t level_idc, ByteBuf *out) {
    BitWriter bw;
    bw_init(&bw, 256);

    bw_bits(&bw, 4, 0); /* sps_video_parameter_set_id */
    bw_bits(&bw, 3, 0); /* sps_max_sub_layers_minus1 */
    bw_bit(&bw, 1);     /* sps_temporal_id_nesting_flag */
    write_hevc_ptl(&bw, profile_idc, level_idc);
    bw_ue(&bw, 0); /* sps_seq_parameter_set_id = 0 */

    uint32_t cfi = pic->pic_fields.bits.chroma_format_idc;
    bw_ue(&bw, cfi);
    if (cfi == 3) bw_bit(&bw, pic->pic_fields.bits.separate_colour_plane_flag);
    bw_ue(&bw, pic->pic_width_in_luma_samples);
    bw_ue(&bw, pic->pic_height_in_luma_samples);

    uint32_t sub_w = (cfi == 1 || cfi == 2) ? 2u : 1u;
    uint32_t sub_h = (cfi == 1) ? 2u : 1u;
    ShengSurface *tgt = drv_find_surface(drv, ctx->cur_target);
    uint32_t disp_w = (tgt && tgt->width > 0) ? tgt->width : ctx->width;
    uint32_t disp_h = (tgt && tgt->height > 0) ? tgt->height : ctx->height;
    /* Only apply conformance crop when display dim is within one CTB (<64 px) of coded dim */
    uint32_t min_cb = 1u << (pic->log2_min_luma_coding_block_size_minus3 + 3u);
    uint32_t max_pad = min_cb > 64u ? min_cb : 64u;
    uint32_t crop_r = (disp_w > 0 && disp_w < pic->pic_width_in_luma_samples &&
                       (pic->pic_width_in_luma_samples - disp_w) < max_pad)
        ? ((pic->pic_width_in_luma_samples - disp_w) / sub_w) : 0u;
    uint32_t crop_b = (disp_h > 0 && disp_h < pic->pic_height_in_luma_samples &&
                       (pic->pic_height_in_luma_samples - disp_h) < max_pad)
        ? ((pic->pic_height_in_luma_samples - disp_h) / sub_h) : 0u;
    if (crop_r > 0 || crop_b > 0) {
        bw_bit(&bw, 1);
        bw_ue(&bw, 0);
        bw_ue(&bw, crop_r);
        bw_ue(&bw, 0);
        bw_ue(&bw, crop_b);
    } else {
        bw_bit(&bw, 0);
    }

    bw_ue(&bw, pic->bit_depth_luma_minus8);
    bw_ue(&bw, pic->bit_depth_chroma_minus8);
    bw_ue(&bw, pic->log2_max_pic_order_cnt_lsb_minus4);

    bw_bit(&bw, 1); /* sps_sub_layer_ordering_info_present_flag */
    uint32_t dpb = pic->sps_max_dec_pic_buffering_minus1;
    if (dpb < 1) dpb = 1;
    bw_ue(&bw, dpb);
    bw_ue(&bw, 0); /* sps_max_num_reorder_pics[0] = 0 */
    bw_ue(&bw, 0); /* sps_max_latency_increase_plus1[0] */

    bw_ue(&bw, pic->log2_min_luma_coding_block_size_minus3);
    bw_ue(&bw, pic->log2_diff_max_min_luma_coding_block_size);
    bw_ue(&bw, pic->log2_min_transform_block_size_minus2);
    bw_ue(&bw, pic->log2_diff_max_min_transform_block_size);
    bw_ue(&bw, pic->max_transform_hierarchy_depth_inter);
    bw_ue(&bw, pic->max_transform_hierarchy_depth_intra);

    bw_bit(&bw, pic->pic_fields.bits.scaling_list_enabled_flag);
    if (pic->pic_fields.bits.scaling_list_enabled_flag) {
        bw_bit(&bw, 0); /* sps_scaling_list_data_present_flag (default scaling lists) */
    }
    bw_bit(&bw, pic->pic_fields.bits.amp_enabled_flag);
    bw_bit(&bw, pic->slice_parsing_fields.bits.sample_adaptive_offset_enabled_flag);
    bw_bit(&bw, pic->pic_fields.bits.pcm_enabled_flag);
    if (pic->pic_fields.bits.pcm_enabled_flag) {
        bw_bits(&bw, 4, pic->pcm_sample_bit_depth_luma_minus1);
        bw_bits(&bw, 4, pic->pcm_sample_bit_depth_chroma_minus1);
        bw_ue(&bw, pic->log2_min_pcm_luma_coding_block_size_minus3);
        bw_ue(&bw, pic->log2_diff_max_min_pcm_luma_coding_block_size);
        bw_bit(&bw, pic->pic_fields.bits.pcm_loop_filter_disabled_flag);
    }

    /* Inline st_ref_pic_set is emitted directly in every non-IDR slice header */
    bw_ue(&bw, 0); /* num_short_term_ref_pic_sets = 0 */
    bw_bit(&bw, pic->slice_parsing_fields.bits.long_term_ref_pics_present_flag);
    if (pic->slice_parsing_fields.bits.long_term_ref_pics_present_flag) {
        bw_ue(&bw, 0); /* num_long_term_ref_pics_sps = 0 */
    }
    bw_bit(&bw, pic->slice_parsing_fields.bits.sps_temporal_mvp_enabled_flag);
    bw_bit(&bw, pic->pic_fields.bits.strong_intra_smoothing_enabled_flag);
    bw_bit(&bw, 0); /* vui_parameters_present_flag */
    bw_bit(&bw, 0); /* sps_extension_present_flag */
    bw_rbsp_trailing(&bw);

    uint8_t hdr[2] = { (33u << 1), 0x01 }; /* SPS_NUT = 33 */
    bb_put_annexb_nal(out, hdr, 2, bw.buf.data, bw.buf.len);
    bw_free(&bw);
}

static void emit_hevc_pps(const VAPictureParameterBufferHEVC *pic, ByteBuf *out) {
    BitWriter bw;
    bw_init(&bw, 256);

    bw_ue(&bw, 0); /* pps_pic_parameter_set_id = 0 */
    bw_ue(&bw, 0); /* pps_seq_parameter_set_id = 0 */
    bw_bit(&bw, pic->slice_parsing_fields.bits.dependent_slice_segments_enabled_flag);
    bw_bit(&bw, pic->slice_parsing_fields.bits.output_flag_present_flag);
    bw_bits(&bw, 3, 0); /* num_extra_slice_header_bits = 0 (we rewrite slice header cleanly) */
    bw_bit(&bw, pic->pic_fields.bits.sign_data_hiding_enabled_flag);
    bw_bit(&bw, pic->slice_parsing_fields.bits.cabac_init_present_flag);
    bw_ue(&bw, pic->num_ref_idx_l0_default_active_minus1);
    bw_ue(&bw, pic->num_ref_idx_l1_default_active_minus1);
    bw_se(&bw, pic->init_qp_minus26);
    bw_bit(&bw, pic->pic_fields.bits.constrained_intra_pred_flag);
    bw_bit(&bw, pic->pic_fields.bits.transform_skip_enabled_flag);
    bw_bit(&bw, pic->pic_fields.bits.cu_qp_delta_enabled_flag);
    if (pic->pic_fields.bits.cu_qp_delta_enabled_flag) {
        bw_ue(&bw, pic->diff_cu_qp_delta_depth);
    }
    bw_se(&bw, pic->pps_cb_qp_offset);
    bw_se(&bw, pic->pps_cr_qp_offset);
    bw_bit(&bw, pic->slice_parsing_fields.bits.pps_slice_chroma_qp_offsets_present_flag);
    bw_bit(&bw, pic->pic_fields.bits.weighted_pred_flag);
    bw_bit(&bw, pic->pic_fields.bits.weighted_bipred_flag);
    bw_bit(&bw, pic->pic_fields.bits.transquant_bypass_enabled_flag);
    bw_bit(&bw, pic->pic_fields.bits.tiles_enabled_flag);
    bw_bit(&bw, pic->pic_fields.bits.entropy_coding_sync_enabled_flag);
    if (pic->pic_fields.bits.tiles_enabled_flag) {
        bw_ue(&bw, pic->num_tile_columns_minus1);
        bw_ue(&bw, pic->num_tile_rows_minus1);
        bw_bit(&bw, 0); /* uniform_spacing_flag = 0 (VA always populates explicit sizes) */
        for (int i = 0; i < pic->num_tile_columns_minus1 && i < 19; i++)
            bw_ue(&bw, pic->column_width_minus1[i]);
        for (int i = 0; i < pic->num_tile_rows_minus1 && i < 21; i++)
            bw_ue(&bw, pic->row_height_minus1[i]);
        bw_bit(&bw, pic->pic_fields.bits.loop_filter_across_tiles_enabled_flag);
    }
    bw_bit(&bw, pic->pic_fields.bits.pps_loop_filter_across_slices_enabled_flag);
    bw_bit(&bw, 1); /* deblocking_filter_control_present_flag */
    bw_bit(&bw, pic->slice_parsing_fields.bits.deblocking_filter_override_enabled_flag);
    bw_bit(&bw, pic->slice_parsing_fields.bits.pps_disable_deblocking_filter_flag);
    if (!pic->slice_parsing_fields.bits.pps_disable_deblocking_filter_flag) {
        bw_se(&bw, pic->pps_beta_offset_div2);
        bw_se(&bw, pic->pps_tc_offset_div2);
    }
    bw_bit(&bw, 0); /* pps_scaling_list_data_present_flag */
    bw_bit(&bw, 1); /* lists_modification_present_flag = 1 so RefPicList[0/1] can be encoded explicitly */
    bw_ue(&bw, pic->log2_parallel_merge_level_minus2);
    bw_bit(&bw, 0); /* slice_segment_header_extension_present_flag = 0 */
    bw_bit(&bw, 0); /* pps_extension_present_flag */
    bw_rbsp_trailing(&bw);

    uint8_t hdr[2] = { (34u << 1), 0x01 }; /* PPS_NUT = 34 */
    bb_put_annexb_nal(out, hdr, 2, bw.buf.data, bw.buf.len);
    bw_free(&bw);
}

typedef struct {
    int32_t delta_poc;
    int ref_idx; /* index into ReferenceFrames[15] */
    bool used;
} HevcRpsEntry;

static int cmp_neg_desc(const void *a, const void *b) {
    /* Negative deltas: closest to 0 first (e.g. -1, -2, -4 -> ascending abs) */
    int32_t da = ((const HevcRpsEntry *)a)->delta_poc;
    int32_t db = ((const HevcRpsEntry *)b)->delta_poc;
    if (da > db) return -1;
    if (da < db) return 1;
    return 0;
}

static int cmp_pos_asc(const void *a, const void *b) {
    /* Positive deltas: closest to 0 first (e.g. +1, +2, +4) */
    int32_t da = ((const HevcRpsEntry *)a)->delta_poc;
    int32_t db = ((const HevcRpsEntry *)b)->delta_poc;
    if (da < db) return -1;
    if (da > db) return 1;
    return 0;
}

static uint32_t ceil_log2(uint32_t v) {
    uint32_t b = 0;
    uint32_t t = v > 0 ? v - 1u : 0u;
    while (t > 0) { t >>= 1; b++; }
    return b;
}

/* Find exact raw byte offset of slice_data() given RBSP offset slice_data_byte_offset */
static size_t find_hevc_raw_slice_data_offset(const uint8_t *nal, size_t nal_len,
                                              const VASliceParameterBufferHEVC *sp) {
    if (sp->slice_data_byte_offset == 0) return 0;
    /* Walk raw NAL counting non-EPB bytes until we reach slice_data_byte_offset */
    size_t rbsp_pos = 0;
    size_t raw_pos = 0;
    int zeros = 0;
    while (raw_pos < nal_len && rbsp_pos < sp->slice_data_byte_offset) {
        uint8_t c = nal[raw_pos++];
        if (zeros >= 2 && c == 0x03) {
            zeros = 0;
            continue;
        }
        rbsp_pos++;
        if (c == 0) zeros++;
        else zeros = 0;
    }
    return raw_pos;
}

static void emit_hevc_rewritten_slice(const VAPictureParameterBufferHEVC *pic,
                                      const VASliceParameterBufferHEVC *sp,
                                      const uint8_t *nal, size_t nal_len,
                                      ByteBuf *out) {
    if (nal_len < 3) return;
    uint8_t nal_type = (nal[0] >> 1) & 0x3fu;
    size_t raw_data_off = find_hevc_raw_slice_data_offset(nal, nal_len, sp);
    if (raw_data_off < 2 || raw_data_off > nal_len) {
        /* Fallback: pass slice untouched */
        static const uint8_t sc[4] = {0, 0, 0, 1};
        bb_put_bytes(out, sc, 4);
        bb_put_bytes(out, nal, nal_len);
        return;
    }

    /* Build active RPS lists from ReferenceFrames[15] */
    HevcRpsEntry neg[16], pos[16], lt[16];
    int n_neg = 0, n_pos = 0, n_lt = 0;
    int32_t cur_poc = pic->CurrPic.pic_order_cnt;

    for (int i = 0; i < 15; i++) {
        const VAPictureHEVC *rf = &pic->ReferenceFrames[i];
        if (rf->picture_id == VA_INVALID_SURFACE || (rf->flags & VA_PICTURE_HEVC_INVALID)) continue;
        bool is_lt = (rf->flags & VA_PICTURE_HEVC_LONG_TERM_REFERENCE) != 0;
        bool st_bef = (rf->flags & VA_PICTURE_HEVC_RPS_ST_CURR_BEFORE) != 0;
        bool st_aft = (rf->flags & VA_PICTURE_HEVC_RPS_ST_CURR_AFTER) != 0;
        bool lt_cur = (rf->flags & VA_PICTURE_HEVC_RPS_LT_CURR) != 0;
        if (is_lt) {
            lt[n_lt++] = (HevcRpsEntry){ .delta_poc = rf->pic_order_cnt, .ref_idx = i, .used = lt_cur };
        } else {
            int32_t dpoc = rf->pic_order_cnt - cur_poc;
            if (dpoc < 0) {
                neg[n_neg++] = (HevcRpsEntry){ .delta_poc = dpoc, .ref_idx = i, .used = st_bef };
            } else if (dpoc > 0) {
                pos[n_pos++] = (HevcRpsEntry){ .delta_poc = dpoc, .ref_idx = i, .used = st_aft };
            }
        }
    }
    if (n_neg > 1) qsort(neg, (size_t)n_neg, sizeof(HevcRpsEntry), cmp_neg_desc);
    if (n_pos > 1) qsort(pos, (size_t)n_pos, sizeof(HevcRpsEntry), cmp_pos_asc);

    /* Compute RefPicListTemp0 and RefPicListTemp1 order per HEVC spec 8.3.4 */
    int st_bef_list[16], st_aft_list[16], lt_cur_list[16];
    int n_sb = 0, n_sa = 0, n_lc = 0;
    for (int i = 0; i < n_neg; i++) if (neg[i].used) st_bef_list[n_sb++] = neg[i].ref_idx;
    for (int i = 0; i < n_pos; i++) if (pos[i].used) st_aft_list[n_sa++] = pos[i].ref_idx;
    for (int i = 0; i < n_lt; i++)  if (lt[i].used)  lt_cur_list[n_lc++] = lt[i].ref_idx;
    int num_poc_total_curr = n_sb + n_sa + n_lc;

    int temp_l0[16], temp_l1[16];
    int t0 = 0, t1 = 0;
    for (int i = 0; i < n_sb; i++) temp_l0[t0++] = st_bef_list[i];
    for (int i = 0; i < n_sa; i++) temp_l0[t0++] = st_aft_list[i];
    for (int i = 0; i < n_lc; i++) temp_l0[t0++] = lt_cur_list[i];
    for (int i = 0; i < n_sa; i++) temp_l1[t1++] = st_aft_list[i];
    for (int i = 0; i < n_sb; i++) temp_l1[t1++] = st_bef_list[i];
    for (int i = 0; i < n_lc; i++) temp_l1[t1++] = lt_cur_list[i];

    BitWriter bw;
    bw_init(&bw, 256);

    bool first_slice = (sp->slice_segment_address == 0);
    bool dep_slice = sp->LongSliceFlags.fields.dependent_slice_segment_flag != 0;
    uint32_t stype = sp->LongSliceFlags.fields.slice_type; /* 0=B, 1=P, 2=I */

    bw_bit(&bw, first_slice ? 1u : 0u);
    if (nal_type >= 16 && nal_type <= 23) {
        bw_bit(&bw, 0); /* no_output_of_prior_pics_flag */
    }
    bw_ue(&bw, 0); /* slice_pic_parameter_set_id = 0 */

    if (!first_slice) {
        if (pic->slice_parsing_fields.bits.dependent_slice_segments_enabled_flag) {
            bw_bit(&bw, dep_slice ? 1u : 0u);
        }
        uint32_t log2_ctb = (uint32_t)pic->log2_min_luma_coding_block_size_minus3 + 3u +
                            (uint32_t)pic->log2_diff_max_min_luma_coding_block_size;
        uint32_t ctb_sz = 1u << log2_ctb;
        uint32_t ctbs_w = (pic->pic_width_in_luma_samples + ctb_sz - 1u) / ctb_sz;
        uint32_t ctbs_h = (pic->pic_height_in_luma_samples + ctb_sz - 1u) / ctb_sz;
        uint32_t addr_bits = ceil_log2(ctbs_w * ctbs_h);
        if (addr_bits > 0) bw_bits(&bw, (int)addr_bits, sp->slice_segment_address);
    }

    if (!dep_slice) {
        bw_ue(&bw, stype);
        if (pic->slice_parsing_fields.bits.output_flag_present_flag) {
            bw_bit(&bw, 1); /* pic_output_flag */
        }
        if (pic->pic_fields.bits.separate_colour_plane_flag) {
            bw_bits(&bw, 2, sp->LongSliceFlags.fields.color_plane_id);
        }

        bool is_idr = (nal_type == 19 || nal_type == 20);
        if (!is_idr) {
            int poc_bits = (int)pic->log2_max_pic_order_cnt_lsb_minus4 + 4;
            uint32_t poc_lsb = (uint32_t)cur_poc & ((1u << poc_bits) - 1u);
            bw_bits(&bw, poc_bits, poc_lsb);

            /* Inline short_term_ref_pic_set (short_term_ref_pic_set_sps_flag = 0) */
            bw_bit(&bw, 0);
            bw_ue(&bw, (uint32_t)n_neg);
            bw_ue(&bw, (uint32_t)n_pos);
            int32_t prev = 0;
            for (int i = 0; i < n_neg; i++) {
                uint32_t diff = (uint32_t)(prev - neg[i].delta_poc);
                bw_ue(&bw, diff > 0 ? diff - 1u : 0u);
                bw_bit(&bw, neg[i].used ? 1u : 0u);
                prev = neg[i].delta_poc;
            }
            prev = 0;
            for (int i = 0; i < n_pos; i++) {
                uint32_t diff = (uint32_t)(pos[i].delta_poc - prev);
                bw_ue(&bw, diff > 0 ? diff - 1u : 0u);
                bw_bit(&bw, pos[i].used ? 1u : 0u);
                prev = pos[i].delta_poc;
            }

            if (pic->slice_parsing_fields.bits.long_term_ref_pics_present_flag) {
                bw_ue(&bw, (uint32_t)n_lt);
                int32_t max_poc_lsb = 1 << poc_bits;
                int32_t cur_msb = cur_poc - (int32_t)((uint32_t)cur_poc & (uint32_t)(max_poc_lsb - 1));
                int32_t prev_delta_msb = 0;
                for (int i = 0; i < n_lt; i++) {
                    uint32_t lsb = (uint32_t)lt[i].delta_poc & ((1u << poc_bits) - 1u);
                    bw_bits(&bw, poc_bits, lsb);
                    bw_bit(&bw, lt[i].used ? 1u : 0u);
                    int32_t lt_msb = lt[i].delta_poc - (int32_t)lsb;
                    int32_t delta_msb = (cur_msb - lt_msb) / max_poc_lsb;
                    if (delta_msb > 0 || prev_delta_msb > 0) {
                        bool reset = (i == 0) || (lsb != ((uint32_t)lt[i - 1].delta_poc & ((1u << poc_bits) - 1u)));
                        int32_t cycle = reset ? delta_msb : (delta_msb - prev_delta_msb);
                        if (cycle < 0) cycle = 0;
                        bw_bit(&bw, 1); /* delta_poc_msb_present_flag = 1 */
                        bw_ue(&bw, (uint32_t)cycle);
                        prev_delta_msb = delta_msb;
                    } else {
                        bw_bit(&bw, 0); /* delta_poc_msb_present_flag = 0 */
                        prev_delta_msb = 0;
                    }
                }
            }

            if (pic->slice_parsing_fields.bits.sps_temporal_mvp_enabled_flag) {
                bw_bit(&bw, sp->LongSliceFlags.fields.slice_temporal_mvp_enabled_flag);
            }
        }

        if (pic->slice_parsing_fields.bits.sample_adaptive_offset_enabled_flag) {
            bw_bit(&bw, sp->LongSliceFlags.fields.slice_sao_luma_flag);
            if (pic->pic_fields.bits.chroma_format_idc != 0) {
                bw_bit(&bw, sp->LongSliceFlags.fields.slice_sao_chroma_flag);
            }
        }

        if (stype == 1 || stype == 0) { /* P or B */
            uint32_t n_l0 = sp->num_ref_idx_l0_active_minus1;
            uint32_t n_l1 = sp->num_ref_idx_l1_active_minus1;
            bw_bit(&bw, 1); /* num_ref_idx_active_override_flag = 1 */
            bw_ue(&bw, n_l0);
            if (stype == 0) bw_ue(&bw, n_l1);

            /* ref_pic_lists_modification (always enabled in our PPS when num_poc_total_curr > 1) */
            if (num_poc_total_curr > 1 && t0 > 0) {
                int entry_bits = (int)ceil_log2((uint32_t)num_poc_total_curr);
                /* Check if L0 differs from default temp_l0 */
                bool mod_l0 = false;
                uint32_t idx_l0[16];
                for (uint32_t i = 0; i <= n_l0 && i < 15; i++) {
                    int want = sp->RefPicList[0][i];
                    int def = temp_l0[i % (uint32_t)t0];
                    if (want != def) mod_l0 = true;
                    uint32_t found = 0;
                    for (int k = 0; k < t0; k++) {
                        if (temp_l0[k] == want) { found = (uint32_t)k; break; }
                    }
                    idx_l0[i] = found;
                }
                bw_bit(&bw, mod_l0 ? 1u : 0u);
                if (mod_l0) {
                    for (uint32_t i = 0; i <= n_l0 && i < 15; i++)
                        bw_bits(&bw, entry_bits, idx_l0[i]);
                }

                if (stype == 0 && t1 > 0) {
                    bool mod_l1 = false;
                    uint32_t idx_l1[16];
                    for (uint32_t i = 0; i <= n_l1 && i < 15; i++) {
                        int want = sp->RefPicList[1][i];
                        int def = temp_l1[i % (uint32_t)t1];
                        if (want != def) mod_l1 = true;
                        uint32_t found = 0;
                        for (int k = 0; k < t1; k++) {
                            if (temp_l1[k] == want) { found = (uint32_t)k; break; }
                        }
                        idx_l1[i] = found;
                    }
                    bw_bit(&bw, mod_l1 ? 1u : 0u);
                    if (mod_l1) {
                        for (uint32_t i = 0; i <= n_l1 && i < 15; i++)
                            bw_bits(&bw, entry_bits, idx_l1[i]);
                    }
                } else if (stype == 0) {
                    bw_bit(&bw, 0);
                }
            }

            if (stype == 0) bw_bit(&bw, sp->LongSliceFlags.fields.mvd_l1_zero_flag);
            if (pic->slice_parsing_fields.bits.cabac_init_present_flag) {
                bw_bit(&bw, sp->LongSliceFlags.fields.cabac_init_flag);
            }
            if (sp->LongSliceFlags.fields.slice_temporal_mvp_enabled_flag) {
                bool coll_l0 = true;
                if (stype == 0) {
                    coll_l0 = sp->LongSliceFlags.fields.collocated_from_l0_flag != 0;
                    bw_bit(&bw, coll_l0 ? 1u : 0u);
                }
                if ((coll_l0 && n_l0 > 0) || (!coll_l0 && n_l1 > 0)) {
                    bw_ue(&bw, sp->collocated_ref_idx != 0xff ? sp->collocated_ref_idx : 0u);
                }
            }

            if ((pic->pic_fields.bits.weighted_pred_flag && stype == 1) ||
                (pic->pic_fields.bits.weighted_bipred_flag && stype == 0)) {
                bw_ue(&bw, sp->luma_log2_weight_denom);
                if (pic->pic_fields.bits.chroma_format_idc != 0)
                    bw_se(&bw, sp->delta_chroma_log2_weight_denom);
                int chroma_denom = (int)sp->luma_log2_weight_denom + sp->delta_chroma_log2_weight_denom;
                int wp_off = 1 << (7 + pic->bit_depth_chroma_minus8);
                /* L0 weights */
                for (uint32_t i = 0; i <= n_l0 && i < 15; i++) {
                    bool lf = (sp->delta_luma_weight_l0[i] != 0 || sp->luma_offset_l0[i] != 0);
                    bw_bit(&bw, lf ? 1u : 0u);
                }
                if (pic->pic_fields.bits.chroma_format_idc != 0) {
                    for (uint32_t i = 0; i <= n_l0 && i < 15; i++) {
                        bool cf = (sp->delta_chroma_weight_l0[i][0] != 0 || sp->delta_chroma_weight_l0[i][1] != 0 ||
                                   sp->ChromaOffsetL0[i][0] != 0 || sp->ChromaOffsetL0[i][1] != 0);
                        bw_bit(&bw, cf ? 1u : 0u);
                    }
                }
                for (uint32_t i = 0; i <= n_l0 && i < 15; i++) {
                    bool lf = (sp->delta_luma_weight_l0[i] != 0 || sp->luma_offset_l0[i] != 0);
                    if (lf) {
                        bw_se(&bw, sp->delta_luma_weight_l0[i]);
                        bw_se(&bw, sp->luma_offset_l0[i]);
                    }
                    if (pic->pic_fields.bits.chroma_format_idc != 0) {
                        bool cf = (sp->delta_chroma_weight_l0[i][0] != 0 || sp->delta_chroma_weight_l0[i][1] != 0 ||
                                   sp->ChromaOffsetL0[i][0] != 0 || sp->ChromaOffsetL0[i][1] != 0);
                        if (cf) {
                            for (int c = 0; c < 2; c++) {
                                bw_se(&bw, sp->delta_chroma_weight_l0[i][c]);
                                int w = (1 << chroma_denom) + sp->delta_chroma_weight_l0[i][c];
                                int delta_off = sp->ChromaOffsetL0[i][c] - wp_off + ((wp_off * w) >> chroma_denom);
                                bw_se(&bw, delta_off);
                            }
                        }
                    }
                }
                /* L1 weights (B slice) */
                if (stype == 0) {
                    for (uint32_t i = 0; i <= n_l1 && i < 15; i++) {
                        bool lf = (sp->delta_luma_weight_l1[i] != 0 || sp->luma_offset_l1[i] != 0);
                        bw_bit(&bw, lf ? 1u : 0u);
                    }
                    if (pic->pic_fields.bits.chroma_format_idc != 0) {
                        for (uint32_t i = 0; i <= n_l1 && i < 15; i++) {
                            bool cf = (sp->delta_chroma_weight_l1[i][0] != 0 || sp->delta_chroma_weight_l1[i][1] != 0 ||
                                       sp->ChromaOffsetL1[i][0] != 0 || sp->ChromaOffsetL1[i][1] != 0);
                            bw_bit(&bw, cf ? 1u : 0u);
                        }
                    }
                    for (uint32_t i = 0; i <= n_l1 && i < 15; i++) {
                        bool lf = (sp->delta_luma_weight_l1[i] != 0 || sp->luma_offset_l1[i] != 0);
                        if (lf) {
                            bw_se(&bw, sp->delta_luma_weight_l1[i]);
                            bw_se(&bw, sp->luma_offset_l1[i]);
                        }
                        if (pic->pic_fields.bits.chroma_format_idc != 0) {
                            bool cf = (sp->delta_chroma_weight_l1[i][0] != 0 || sp->delta_chroma_weight_l1[i][1] != 0 ||
                                       sp->ChromaOffsetL1[i][0] != 0 || sp->ChromaOffsetL1[i][1] != 0);
                            if (cf) {
                                for (int c = 0; c < 2; c++) {
                                    bw_se(&bw, sp->delta_chroma_weight_l1[i][c]);
                                    int w = (1 << chroma_denom) + sp->delta_chroma_weight_l1[i][c];
                                    int delta_off = sp->ChromaOffsetL1[i][c] - wp_off + ((wp_off * w) >> chroma_denom);
                                    bw_se(&bw, delta_off);
                                }
                            }
                        }
                    }
                }
            }

            bw_ue(&bw, sp->five_minus_max_num_merge_cand);
        }

        bw_se(&bw, sp->slice_qp_delta);
        if (pic->slice_parsing_fields.bits.pps_slice_chroma_qp_offsets_present_flag) {
            bw_se(&bw, sp->slice_cb_qp_offset);
            bw_se(&bw, sp->slice_cr_qp_offset);
        }

        bool deblk_disabled = pic->slice_parsing_fields.bits.pps_disable_deblocking_filter_flag != 0;
        if (pic->slice_parsing_fields.bits.deblocking_filter_override_enabled_flag) {
            bool override = (sp->LongSliceFlags.fields.slice_deblocking_filter_disabled_flag != deblk_disabled) ||
                            (!sp->LongSliceFlags.fields.slice_deblocking_filter_disabled_flag &&
                             (sp->slice_beta_offset_div2 != pic->pps_beta_offset_div2 ||
                              sp->slice_tc_offset_div2 != pic->pps_tc_offset_div2));
            bw_bit(&bw, override ? 1u : 0u);
            if (override) {
                deblk_disabled = sp->LongSliceFlags.fields.slice_deblocking_filter_disabled_flag != 0;
                bw_bit(&bw, deblk_disabled ? 1u : 0u);
                if (!deblk_disabled) {
                    bw_se(&bw, sp->slice_beta_offset_div2);
                    bw_se(&bw, sp->slice_tc_offset_div2);
                }
            }
        }

        if (pic->pic_fields.bits.pps_loop_filter_across_slices_enabled_flag &&
            (sp->LongSliceFlags.fields.slice_sao_luma_flag ||
             sp->LongSliceFlags.fields.slice_sao_chroma_flag ||
             !deblk_disabled)) {
            bw_bit(&bw, sp->LongSliceFlags.fields.slice_loop_filter_across_slices_enabled_flag);
        }
    }

    /* Entry point offsets for tiles / WPP */
    if (pic->pic_fields.bits.tiles_enabled_flag || pic->pic_fields.bits.entropy_coding_sync_enabled_flag) {
        if (sp->num_entry_point_offsets == 0) {
            bw_ue(&bw, 0);
        } else {
            /* Parse exact entry_point_offset_minus1 values from original slice header RBSP */
            uint8_t orig_rbsp[2048];
            size_t orig_rlen = nal_to_rbsp(nal + 2, raw_data_off - 2 > sizeof(orig_rbsp) ? sizeof(orig_rbsp) : raw_data_off - 2,
                                           orig_rbsp, sizeof(orig_rbsp));
            /* In HEVC, entry_offset_to_subset_array is unused by some clients; locate via scanning if present,
             * else emit 0 if unparseable (most streams with WPP/tiles have entry_point_offsets at end of header) */
            bool copied_eps = false;
            if (orig_rlen > 0) {
                /* Find trailing 1-bit of byte_alignment at end of orig_rbsp */
                size_t total_bits = orig_rlen * 8;
                while (total_bits > 0) {
                    size_t bp = total_bits - 1;
                    if ((orig_rbsp[bp >> 3] >> (7 - (bp & 7))) & 1u) {
                        total_bits = bp;
                        break;
                    }
                    total_bits--;
                }
                /* Validate BOTH ue(num_entry_point_offsets) + ue(ol) and payload byte sum */
                int num_ue_bits = 1;
                { uint32_t c = (uint32_t)sp->num_entry_point_offsets + 1u; int z = 0; while (c > 1) { c >>= 1; z++; } num_ue_bits = 2 * z + 1; }
                size_t payload_bytes = (nal_len > raw_data_off) ? (nal_len - raw_data_off) : 0;
                for (int ol = 0; ol < 32; ol++) {
                    size_t ep_bits = (size_t)sp->num_entry_point_offsets * (size_t)(ol + 1);
                    int ol_ue_bits = 1;
                    { uint32_t c = (uint32_t)ol + 1u; int z = 0; while (c > 1) { c >>= 1; z++; } ol_ue_bits = 2 * z + 1; }
                    size_t need = ep_bits + (size_t)ol_ue_bits + (size_t)num_ue_bits;
                    if (total_bits < need) continue;
                    size_t start_bit = total_bits - need;
                    BitReader br;
                    br_init(&br, orig_rbsp, orig_rlen);
                    br.bit_pos = start_bit;
                    if (br_ue(&br) != sp->num_entry_point_offsets || br.error) continue;
                    if ((int)br_ue(&br) != ol || br.error) continue;
                    BitReader br_chk = br;
                    uint64_t sum = 0;
                    for (uint16_t k = 0; k < sp->num_entry_point_offsets; k++) {
                        sum += (uint64_t)br_bits(&br_chk, ol + 1) + 1u;
                    }
                    if (!br_chk.error && (payload_bytes == 0 || sum < payload_bytes)) {
                        bw_ue(&bw, sp->num_entry_point_offsets);
                        bw_ue(&bw, (uint32_t)ol);
                        for (uint16_t k = 0; k < sp->num_entry_point_offsets; k++) {
                            uint32_t val = br_bits(&br, ol + 1);
                            bw_bits(&bw, ol + 1, val);
                        }
                        copied_eps = true;
                        break;
                    }
                }
            }
            if (!copied_eps) bw_ue(&bw, 0);
        }
    }

    /* byte_alignment() at end of slice_segment_header() */
    bw_rbsp_trailing(&bw);

    /* Emit start code + 2-byte original NAL header + Annex-B escaped rewritten header + untouched CABAC payload */
    bb_put_annexb_nal(out, nal, 2, bw.buf.data, bw.buf.len);
    if (raw_data_off < nal_len) {
        bb_put_bytes(out, nal + raw_data_off, nal_len - raw_data_off);
    }
    bw_free(&bw);
}

bool synth_hevc_frame(ShengDriver *drv, ShengContext *ctx, ByteBuf *out) {
    ShengBuffer *pb = drv_find_buffer(drv, ctx->pic_param_buf);
    if (!pb || !pb->data || pb->alloc_size < sizeof(VAPictureParameterBufferHEVC)) return false;
    if (ctx->num_slice_param_bufs <= 0 || ctx->num_slice_data_bufs <= 0) return false;

    const VAPictureParameterBufferHEVC *pic = (const VAPictureParameterBufferHEVC *)pb->data;

    uint8_t profile_idc = (ctx->profile == VAProfileHEVCMain10 || pic->bit_depth_luma_minus8 > 0) ? 2 : 1;
    uint32_t pixels = (uint32_t)pic->pic_width_in_luma_samples * (uint32_t)pic->pic_height_in_luma_samples;
    uint8_t level_idc = (pixels > 8912896u) ? 180u : 153u; /* Level 6.0 or 5.1 */

    /* Build full VPS/SPS/PPS header fingerprint */
    uint8_t hkey[128];
    memset(hkey, 0, sizeof(hkey));
    hkey[0] = profile_idc;
    hkey[1] = pic->bit_depth_luma_minus8;
    hkey[2] = pic->bit_depth_chroma_minus8;
    hkey[3] = pic->log2_max_pic_order_cnt_lsb_minus4;
    memcpy(hkey + 4, &pic->pic_width_in_luma_samples, 2);
    memcpy(hkey + 6, &pic->pic_height_in_luma_samples, 2);
    memcpy(hkey + 8, &pic->pic_fields.value, 4);
    uint32_t spf = pic->slice_parsing_fields.value & ~(7u << 11); /* ignore Rap/Idr/Intra flags */
    memcpy(hkey + 12, &spf, 4);
    hkey[16] = pic->sps_max_dec_pic_buffering_minus1;
    hkey[17] = pic->log2_min_luma_coding_block_size_minus3;
    hkey[18] = pic->log2_diff_max_min_luma_coding_block_size;
    hkey[19] = (uint8_t)pic->init_qp_minus26;
    hkey[20] = pic->num_tile_columns_minus1;
    hkey[21] = pic->num_tile_rows_minus1;
    hkey[22] = (uint8_t)pic->pps_cb_qp_offset;
    hkey[23] = (uint8_t)pic->pps_cr_qp_offset;
    hkey[24] = (uint8_t)pic->pps_beta_offset_div2;
    hkey[25] = (uint8_t)pic->pps_tc_offset_div2;
    hkey[26] = pic->num_ref_idx_l0_default_active_minus1;
    hkey[27] = pic->num_ref_idx_l1_default_active_minus1;
    hkey[28] = pic->diff_cu_qp_delta_depth;
    hkey[29] = pic->log2_parallel_merge_level_minus2;
    if (pic->pic_fields.bits.tiles_enabled_flag) {
        memcpy(hkey + 32, pic->column_width_minus1, sizeof(pic->column_width_minus1));
        memcpy(hkey + 72, pic->row_height_minus1, sizeof(pic->row_height_minus1));
    }

    bool is_rap = pic->slice_parsing_fields.bits.RapPicFlag || pic->slice_parsing_fields.bits.IdrPicFlag;
    bool emit_hdrs = !ctx->hevc.headers_sent || is_rap ||
                     memcmp(ctx->hevc.last_hdr_key, hkey, sizeof(hkey)) != 0;
    if (emit_hdrs) {
        emit_hevc_vps(pic, profile_idc, level_idc, out);
        emit_hevc_sps(drv, ctx, pic, profile_idc, level_idc, out);
        emit_hevc_pps(pic, out);
        memcpy(ctx->hevc.last_hdr_key, hkey, sizeof(hkey));
        ctx->hevc.headers_sent = true;
    }

    for (int i = 0; i < ctx->num_slice_param_bufs; i++) {
        ShengBuffer *spb = drv_find_buffer(drv, ctx->slice_param_bufs[i]);
        int di = (i < ctx->num_slice_data_bufs) ? i : (ctx->num_slice_data_bufs - 1);
        ShengBuffer *sdb = drv_find_buffer(drv, ctx->slice_data_bufs[di]);
        if (!spb || !spb->data || !sdb || !sdb->data) continue;

        uint32_t ne = spb->num_elements ? spb->num_elements : 1;
        const VASliceParameterBufferHEVC *sps = (const VASliceParameterBufferHEVC *)spb->data;
        for (uint32_t e = 0; e < ne; e++) {
            uint32_t off = sps[e].slice_data_offset;
            uint32_t sz = sps[e].slice_data_size;
            if (off >= sdb->alloc_size || sz == 0) continue;
            if (off + sz > sdb->alloc_size) sz = (uint32_t)(sdb->alloc_size - off);
            size_t nlen = sz;
            const uint8_t *nal = skip_start_code(sdb->data + off, &nlen);
            if (nlen > 2) {
                emit_hevc_rewritten_slice(pic, &sps[e], nal, nlen, out);
            }
        }
    }

    return !out->error && out->len > 0;
}
