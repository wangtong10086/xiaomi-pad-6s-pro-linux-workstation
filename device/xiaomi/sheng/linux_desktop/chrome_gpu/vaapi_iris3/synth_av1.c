#include "vaapi_driver.h"

#include <string.h>

/* Emit an OBU with obu_has_size_field = 1 (LEB128 length) */
static void emit_obu(ByteBuf *out, uint8_t obu_type, const uint8_t *payload, size_t len) {
    uint8_t hdr = (uint8_t)((obu_type << 3) | (1u << 1)); /* obu_has_size_field = 1 */
    bb_put_u8(out, hdr);
    bb_put_leb128(out, len);
    if (len > 0 && payload) bb_put_bytes(out, payload, len);
}

static void emit_av1_seq_header(ShengContext *ctx, const VADecPictureParameterBufferAV1 *pic,
                                uint32_t max_w, uint32_t max_h, ByteBuf *out) {
    (void)ctx;
    BitWriter bw;
    bw_init(&bw, 128);

    bw_bits(&bw, 3, pic->profile);
    bw_bit(&bw, 0); /* still_picture = 0 */
    bw_bit(&bw, 0); /* reduced_still_picture_header = 0 */
    bw_bit(&bw, 0); /* timing_info_present_flag = 0 */
    bw_bit(&bw, 0); /* initial_display_delay_present_flag = 0 */
    bw_bits(&bw, 5, 0); /* operating_points_cnt_minus_1 = 0 */
    bw_bits(&bw, 12, 0); /* operating_point_idc[0] = 0 */
    uint8_t lvl = (max_w * max_h > 8912896u) ? 17u : 13u; /* 6.1 or 5.1 */
    bw_bits(&bw, 5, lvl);
    if (lvl > 7) bw_bit(&bw, 0); /* seq_tier[0] = 0 */

    bw_bits(&bw, 4, 15); /* frame_width_bits_minus_1 = 15 (16 bits) */
    bw_bits(&bw, 4, 15); /* frame_height_bits_minus_1 = 15 (16 bits) */
    bw_bits(&bw, 16, max_w - 1u);
    bw_bits(&bw, 16, max_h - 1u);
    bw_bit(&bw, 0); /* frame_id_numbers_present_flag = 0 */

    bw_bit(&bw, pic->seq_info_fields.fields.use_128x128_superblock);
    bw_bit(&bw, pic->seq_info_fields.fields.enable_filter_intra);
    bw_bit(&bw, pic->seq_info_fields.fields.enable_intra_edge_filter);
    bw_bit(&bw, pic->seq_info_fields.fields.enable_interintra_compound);
    bw_bit(&bw, pic->seq_info_fields.fields.enable_masked_compound);
    bw_bit(&bw, 1); /* enable_warped_motion = 1 */
    bw_bit(&bw, pic->seq_info_fields.fields.enable_dual_filter);
    bw_bit(&bw, pic->seq_info_fields.fields.enable_order_hint);
    if (pic->seq_info_fields.fields.enable_order_hint) {
        bw_bit(&bw, pic->seq_info_fields.fields.enable_jnt_comp);
        bw_bit(&bw, 1); /* enable_ref_frame_mvs = 1 */
    }
    bw_bit(&bw, 1); /* seq_choose_screen_content_tools = 1 (SELECT_SCREEN_CONTENT_TOOLS) */
    bw_bit(&bw, 1); /* seq_choose_integer_mv = 1 (SELECT_INTEGER_MV) */
    if (pic->seq_info_fields.fields.enable_order_hint) {
        bw_bits(&bw, 3, pic->order_hint_bits_minus_1);
    }
    bw_bit(&bw, 1); /* enable_superres = 1 */
    bw_bit(&bw, pic->seq_info_fields.fields.enable_cdef);
    bw_bit(&bw, 1); /* enable_restoration = 1 */

    /* color_config() */
    uint8_t high_bd = (pic->bit_depth_idx >= 1) ? 1u : 0u;
    bool twelve_bit = (pic->profile == 2 && pic->bit_depth_idx == 2);
    bw_bit(&bw, high_bd);
    if (pic->profile == 2 && high_bd) {
        bw_bit(&bw, twelve_bit ? 1u : 0u);
    }
    bool mono = false;
    if (pic->profile != 1) {
        mono = pic->seq_info_fields.fields.mono_chrome != 0;
        bw_bit(&bw, mono ? 1u : 0u);
    }
    bw_bit(&bw, 0); /* color_description_present_flag = 0 */
    bw_bit(&bw, pic->seq_info_fields.fields.color_range);
    if (!mono) {
        bool sub_x = true, sub_y = true;
        if (pic->profile == 0) {
            sub_x = true; sub_y = true;
        } else if (pic->profile == 1) {
            sub_x = false; sub_y = false;
        } else {
            if (twelve_bit) {
                sub_x = pic->seq_info_fields.fields.subsampling_x != 0;
                bw_bit(&bw, sub_x ? 1u : 0u);
                if (sub_x) {
                    sub_y = pic->seq_info_fields.fields.subsampling_y != 0;
                    bw_bit(&bw, sub_y ? 1u : 0u);
                } else {
                    sub_y = false;
                }
            } else {
                sub_x = true; sub_y = false;
            }
        }
        if (sub_x && sub_y) {
            bw_bits(&bw, 2, 0); /* chroma_sample_position */
        }
        bw_bit(&bw, 1); /* separate_uv_delta_q = 1 */
    }

    bw_bit(&bw, pic->seq_info_fields.fields.film_grain_params_present);
    bw_av1_trailing(&bw);

    emit_obu(out, 1 /* OBU_SEQUENCE_HEADER */, bw.buf.data, bw.buf.len);
    bw_free(&bw);
}

static inline int32_t av1_floor_shr(int32_t x, int sh) {
    if (sh <= 0) return x;
    if (x >= 0) return x >> sh;
    return -((int32_t)(((uint32_t)(-x) + (1u << sh) - 1u) >> sh));
}

/* AV1 subexp coding helpers (spec 5.9.25..5.9.28) for global motion params */
static void av1_write_subexp(BitWriter *bw, uint32_t num_syms, uint32_t v) {
    uint32_t i = 0;
    uint32_t mk = 0;
    const int k = 3;
    for (;;) {
        int b2 = i ? (k + (int)i - 1) : k;
        uint32_t a = 1u << b2;
        if (num_syms <= mk + 3u * a) {
            bw_ns(bw, num_syms - mk, v - mk);
            return;
        }
        if (v < mk + a) {
            bw_bit(bw, 0);
            bw_bits(bw, b2, v - mk);
            return;
        }
        bw_bit(bw, 1);
        i++;
        mk += a;
    }
}

static uint32_t av1_recenter_nonneg(uint32_t r, uint32_t v) {
    if (v > 2u * r) return v;
    if (v >= r) return 2u * (v - r);
    return 2u * (r - v) - 1u;
}

static void av1_write_signed_subexp_with_ref(BitWriter *bw, int32_t low, int32_t high, int32_t r, int32_t v) {
    int32_t x = v - low;
    int32_t n = high - low;
    int32_t ref = r - low;
    uint32_t u;
    if ((ref << 1) <= n) {
        u = av1_recenter_nonneg((uint32_t)ref, (uint32_t)x);
    } else {
        u = av1_recenter_nonneg((uint32_t)(n - 1 - ref), (uint32_t)(n - 1 - x));
    }
    av1_write_subexp(bw, (uint32_t)n, u);
}

/* AV1 Spec 5.9.25 read_global_param(type, ref, idx) exact inverse encoder */
static void write_gm_param(BitWriter *bw, int type, int idx, int32_t val, int32_t prev_val,
                           bool allow_hp, int32_t *out_decoded) {
    int abs_bits, prec_bits;
    if (idx < 2) {
        if (type == VAAV1TransformationTranslation) {
            abs_bits  = 9 - (allow_hp ? 0 : 1); /* GM_ABS_TRANS_ONLY_BITS - !allow_high_precision_mv */
            prec_bits = 3 - (allow_hp ? 0 : 1); /* GM_TRANS_ONLY_PREC_BITS - !allow_high_precision_mv */
        } else {
            abs_bits  = 12; /* GM_ABS_TRANS_BITS */
            prec_bits = 6;  /* GM_TRANS_PREC_BITS */
        }
    } else {
        abs_bits  = 12; /* GM_ABS_ALPHA_BITS */
        prec_bits = 15; /* GM_ALPHA_PREC_BITS */
    }
    int prec_diff = 16 - prec_bits; /* WARPEDMODEL_PREC_BITS - precBits */
    int32_t round_off = (idx == 2 || idx == 5) ? (1 << 16) : 0;
    int32_t sub       = (idx == 2 || idx == 5) ? (1 << prec_bits) : 0;
    int32_t mx        = 1 << abs_bits;
    int32_t r         = av1_floor_shr(prev_val, prec_diff) - sub;
    int32_t half      = (prec_diff > 0) ? (1 << (prec_diff - 1)) : 0;
    int32_t v         = av1_floor_shr(val - round_off + half, prec_diff);
    if (v < -mx) v = -mx;
    if (v >  mx) v =  mx;
    if (r < -mx) r = -mx;
    if (r >  mx) r =  mx;
    av1_write_signed_subexp_with_ref(bw, -mx, mx + 1, r, v);
    if (out_decoded) {
        *out_decoded = (v << prec_diff) + round_off;
    }
}

static int av1_uniform_tile_count(int sb_dim, int log2_tiles) {
    int tile_sb = (sb_dim + (1 << log2_tiles) - 1) >> log2_tiles;
    if (tile_sb < 1) tile_sb = 1;
    int cnt = 0;
    for (int s = 0; s < sb_dim; s += tile_sb) cnt++;
    return cnt;
}

static void av1_reset_gm_defaults(int32_t gm[7][6]) {
    for (int r = 0; r < 7; r++) {
        gm[r][0] = 0;
        gm[r][1] = 0;
        gm[r][2] = 1 << 16;
        gm[r][3] = 0;
        gm[r][4] = 0;
        gm[r][5] = 1 << 16;
    }
}

static void write_delta_q(BitWriter *bw, int8_t delta) {
    if (delta == 0) {
        bw_bit(bw, 0);
    } else {
        bw_bit(bw, 1);
        bw_su(bw, 7, delta);
    }
}

/* AV1 Spec 5.9.3 get_relative_dist(a, b) */
static int av1_relative_dist(int a, int b, int order_hint_bits) {
    if (order_hint_bits <= 0) return 0;
    int diff = a - b;
    int m = 1 << (order_hint_bits - 1);
    diff = (diff & (m - 1)) - (diff & m);
    return diff;
}

/* AV1 Spec 5.9.22 skip_mode_params() exact skip_mode_allowed computation */
static bool av1_compute_skip_mode_allowed(const VADecPictureParameterBufferAV1 *pic,
                                          const uint8_t mapped_ref_idx[7],
                                          const uint8_t slot_oh[8]) {
    uint32_t ft = pic->pic_info_fields.bits.frame_type;
    if (ft == 0 || ft == 2) return false;
    if (!pic->mode_control_fields.bits.reference_select) return false;
    if (!pic->seq_info_fields.fields.enable_order_hint) return false;

    int oh_bits = (int)pic->order_hint_bits_minus_1 + 1;
    int cur_oh = (int)pic->order_hint;
    int forward_idx = -1, forward_hint = 0;
    int backward_idx = -1, backward_hint = 0;

    for (int i = 0; i < 7; i++) {
        int ref_hint = (int)slot_oh[mapped_ref_idx[i] & 7u];
        int dist = av1_relative_dist(ref_hint, cur_oh, oh_bits);
        if (dist < 0) {
            if (forward_idx < 0 || av1_relative_dist(ref_hint, forward_hint, oh_bits) > 0) {
                forward_hint = ref_hint;
                forward_idx = i;
            }
        } else if (dist > 0) {
            if (backward_idx < 0 || av1_relative_dist(ref_hint, backward_hint, oh_bits) < 0) {
                backward_hint = ref_hint;
                backward_idx = i;
            }
        }
    }

    if (forward_idx < 0) return false;
    if (backward_idx >= 0) return true;

    /* No backward ref -> check if a second distinct forward ref exists */
    int second_fwd_idx = -1, second_fwd_hint = 0;
    for (int i = 0; i < 7; i++) {
        int ref_hint = (int)slot_oh[mapped_ref_idx[i] & 7u];
        if (av1_relative_dist(ref_hint, forward_hint, oh_bits) < 0) {
            if (second_fwd_idx < 0 || av1_relative_dist(ref_hint, second_fwd_hint, oh_bits) > 0) {
                second_fwd_hint = ref_hint;
                second_fwd_idx = i;
            }
        }
    }
    return second_fwd_idx >= 0;
}

void av1_synth_cleanup(Av1SynthState *st) {
    if (!st) return;
    bb_free(&st->pending.tile_data);
    st->pending.valid = false;
    st->pending.displayed = false;
    st->pending.ntiles = 0;
}

bool av1_capture_pending(ShengDriver *drv, ShengContext *ctx, Av1PendingFrame *dst) {
    if (!drv || !ctx || !dst) return false;
    ShengBuffer *pb = drv_find_buffer(drv, ctx->pic_param_buf);
    if (!pb || !pb->data || pb->alloc_size < sizeof(VADecPictureParameterBufferAV1)) return false;
    if (ctx->num_slice_param_bufs <= 0 || ctx->num_slice_data_bufs <= 0) return false;

    const VADecPictureParameterBufferAV1 *pic = (const VADecPictureParameterBufferAV1 *)pb->data;
    dst->pic = *pic;
    dst->target_id = ctx->cur_target;
    dst->ref_surf = (pic->current_frame != 0 && pic->current_frame != VA_INVALID_SURFACE)
        ? pic->current_frame : ctx->cur_target;
    dst->display_target_id = ctx->cur_target;
    if (pic->seq_info_fields.fields.film_grain_params_present &&
        pic->film_grain_info.film_grain_info_fields.bits.apply_grain &&
        pic->current_display_picture != 0 &&
        pic->current_display_picture != VA_INVALID_SURFACE) {
        dst->display_target_id = pic->current_display_picture;
    }

    if (!dst->tile_data.data) {
        bb_init(&dst->tile_data, 65536);
    } else {
        bb_reset(&dst->tile_data);
    }

    int ntiles = 0;
    for (int i = 0; i < ctx->num_slice_param_bufs; i++) {
        ShengBuffer *spb = drv_find_buffer(drv, ctx->slice_param_bufs[i]);
        int di = (i < ctx->num_slice_data_bufs) ? i : (ctx->num_slice_data_bufs - 1);
        ShengBuffer *sdb = drv_find_buffer(drv, ctx->slice_data_bufs[di]);
        if (!spb || !spb->data || !sdb || !sdb->data) continue;
        uint32_t ne = spb->num_elements ? spb->num_elements : 1;
        const VASliceParameterBufferAV1 *sps = (const VASliceParameterBufferAV1 *)spb->data;
        for (uint32_t e = 0; e < ne && ntiles < 1024; e++) {
            uint32_t off = sps[e].slice_data_offset;
            uint32_t sz = sps[e].slice_data_size;
            if (off >= sdb->alloc_size || sz == 0) continue;
            if (off + sz > sdb->alloc_size) sz = (uint32_t)(sdb->alloc_size - off);
            uint32_t dst_off = (uint32_t)dst->tile_data.len;
            bb_put_bytes(&dst->tile_data, sdb->data + off, sz);
            dst->tiles[ntiles++] = (Av1PendingTile){
                .offset = dst_off,
                .size = sz,
                .row = sps[e].tile_row,
                .col = sps[e].tile_column,
            };
        }
    }
    if (ntiles == 0 || dst->tile_data.error) {
        dst->ntiles = 0;
        dst->valid = false;
        return false;
    }

    /* Sort tiles into raster order (row * tcols + col) */
    uint32_t tcols = pic->tile_cols ? pic->tile_cols : 1u;
    bool ordered = true;
    for (int i = 1; i < ntiles; i++) {
        uint32_t prev_id = (uint32_t)dst->tiles[i - 1].row * tcols + dst->tiles[i - 1].col;
        uint32_t cur_id  = (uint32_t)dst->tiles[i].row * tcols + dst->tiles[i].col;
        if (cur_id < prev_id) { ordered = false; break; }
    }
    if (!ordered) {
        for (int i = 1; i < ntiles; i++) {
            Av1PendingTile key = dst->tiles[i];
            uint32_t key_id = (uint32_t)key.row * tcols + key.col;
            int j = i - 1;
            while (j >= 0 && ((uint32_t)dst->tiles[j].row * tcols + dst->tiles[j].col) > key_id) {
                dst->tiles[j + 1] = dst->tiles[j];
                j--;
            }
            dst->tiles[j + 1] = key;
        }
    }

    dst->ntiles = ntiles;
    dst->valid = true;
    dst->displayed = false;
    return true;
}

bool synth_av1_serialize(ShengContext *ctx, const Av1PendingFrame *pf,
                         uint8_t refresh_flags, bool emit_show_frame,
                         bool commit_dpb, ByteBuf *out) {
    if (!ctx || !pf || pf->ntiles <= 0 || !pf->tile_data.data) return false;

    const VADecPictureParameterBufferAV1 *pic = &pf->pic;
    uint32_t frame_type = pic->pic_info_fields.bits.frame_type; /* 0=KEY, 1=INTER, 2=INTRA_ONLY, 3=SWITCH */
    bool intra_only = (frame_type == 0 || frame_type == 2);
    VASurfaceID ref_surf = pf->ref_surf;

    /* Hidden KEY_FRAME with partial refresh_flags: keep show_frame=0 + append show_existing_frame */
    bool append_sef_for_hidden_key = false;
    bool actual_show_frame = emit_show_frame;
    if (frame_type == 0 && !pic->pic_info_fields.bits.show_frame &&
        emit_show_frame && refresh_flags != 0xff && refresh_flags != 0) {
        actual_show_frame = false;
        append_sef_for_hidden_key = true;
    }

    /* 1. Temporal delimiter OBU */
    emit_obu(out, 2 /* OBU_TEMPORAL_DELIMITER */, NULL, 0);

    /* 2. Sequence header OBU on first frame or KEY_FRAME (never on non-KEY or DPB re-submit) */
    uint32_t frame_w = (uint32_t)pic->frame_width_minus1 + 1u;
    uint32_t frame_h = (uint32_t)pic->frame_height_minus1 + 1u;
    Av1SynthState *st = &ctx->av1;

    if (!st->seq_sent || (frame_type == 0 && !pf->displayed)) {
        uint32_t max_w = frame_w;
        uint32_t max_h = frame_h;
        if (!st->seq_sent) {
            if (ctx->width > max_w) max_w = ctx->width;
            if (ctx->height > max_h) max_h = ctx->height;
        }
        uint8_t seq_key[20];
        memset(seq_key, 0, sizeof(seq_key));
        seq_key[0] = pic->profile;
        seq_key[1] = pic->order_hint_bits_minus_1;
        seq_key[2] = pic->bit_depth_idx;
        memcpy(seq_key + 4, &pic->seq_info_fields.value, 4);
        memcpy(seq_key + 8, &max_w, 4);
        memcpy(seq_key + 12, &max_h, 4);
        emit_av1_seq_header(ctx, pic, max_w, max_h, out);
        memcpy(st->last_seq_key, seq_key, sizeof(seq_key));
        st->seq_max_w = max_w;
        st->seq_max_h = max_h;
        st->seq_sent = true;
    }

    /* 3. Direct 1:1 DPB mapping: Iris3 slot k == VA ref_frame_map[k] */
    uint8_t mapped_ref_idx[7];
    if (frame_type == 0) {
        for (int i = 0; i < 7; i++) mapped_ref_idx[i] = 0;
        if (actual_show_frame) refresh_flags = 0xff;
    } else {
        if (frame_type == 3) refresh_flags = 0xff;
        for (int i = 0; i < 7; i++) {
            uint8_t va_slot = pic->ref_frame_idx[i] & 7u;
            VASurfaceID want = pic->ref_frame_map[va_slot];
            if (want != 0 && want != VA_INVALID_SURFACE && st->iris_slot_surf[va_slot] != want) {
                /* Safety fallback if caller reordered slots externally */
                int found = -1;
                for (int k = 0; k < 8; k++) {
                    if (st->iris_slot_surf[k] == want) { found = k; break; }
                }
                mapped_ref_idx[i] = (uint8_t)(found >= 0 ? found : va_slot);
            } else {
                mapped_ref_idx[i] = va_slot;
            }
        }
    }

    /* 4. Serialize OBU_FRAME = uncompressed_header() + byte_alignment() + tile_group_obu() */
    BitWriter bw;
    bw_init(&bw, 4096);

    bool is_switch = (frame_type == 3);
    bool err_resilient = is_switch || (pic->pic_info_fields.bits.error_resilient_mode != 0);

    bw_bit(&bw, 0); /* show_existing_frame = 0 */
    bw_bits(&bw, 2, frame_type);
    bw_bit(&bw, actual_show_frame ? 1u : 0u);
    if (!actual_show_frame) {
        bw_bit(&bw, 0u); /* showable_frame = 0 (suppress film grain on DPB-only commit) */
    }
    if (frame_type == 3 || (frame_type == 0 && actual_show_frame)) {
        err_resilient = true;
    } else {
        bw_bit(&bw, err_resilient ? 1u : 0u);
    }
    bw_bit(&bw, pic->pic_info_fields.bits.disable_cdf_update);
    bw_bit(&bw, pic->pic_info_fields.bits.allow_screen_content_tools);
    if (pic->pic_info_fields.bits.allow_screen_content_tools) {
        bw_bit(&bw, pic->pic_info_fields.bits.force_integer_mv);
    }

    bool frame_size_override = true;
    if (!(frame_type == 3)) {
        bw_bit(&bw, 1); /* frame_size_override_flag = 1 */
    }
    if (pic->seq_info_fields.fields.enable_order_hint) {
        bw_bits(&bw, pic->order_hint_bits_minus_1 + 1, pic->order_hint);
    }
    uint8_t eff_primary_ref = (intra_only || err_resilient) ? 7u : (pic->primary_ref_frame & 7u);
    if (!intra_only && !err_resilient) {
        bw_bits(&bw, 3, eff_primary_ref);
    }

    if (!(frame_type == 3 || (frame_type == 0 && actual_show_frame))) {
        bw_bits(&bw, 8, refresh_flags);
    }
    if ((!intra_only || refresh_flags != 0xff) && err_resilient && pic->seq_info_fields.fields.enable_order_hint) {
        /* ref_order_hint[0..7] when error_resilient_mode && enable_order_hint */
        for (int i = 0; i < 8; i++) {
            bw_bits(&bw, pic->order_hint_bits_minus_1 + 1, st->iris_slot_order_hint[i]);
        }
    }

    bool use_superres = (pic->pic_info_fields.bits.use_superres != 0) &&
                        (pic->superres_scale_denominator >= 9 && pic->superres_scale_denominator <= 16);
    uint32_t coded_w = frame_w;
    if (use_superres) {
        coded_w = (frame_w * 8u + pic->superres_scale_denominator / 2u) / pic->superres_scale_denominator;
    }

    if (intra_only) {
        /* frame_size() + superres_params() + render_size() */
        if (frame_size_override) {
            bw_bits(&bw, 16, pic->frame_width_minus1);
            bw_bits(&bw, 16, pic->frame_height_minus1);
        }
        bw_bit(&bw, use_superres ? 1u : 0u);
        if (use_superres) bw_bits(&bw, 3, (pic->superres_scale_denominator - 9u) & 7u);
        bw_bit(&bw, 0); /* render_and_frame_size_different = 0 */
        if (pic->pic_info_fields.bits.allow_screen_content_tools && !use_superres) {
            bw_bit(&bw, pic->pic_info_fields.bits.allow_intrabc);
        }
    } else {
        if (pic->seq_info_fields.fields.enable_order_hint) {
            bw_bit(&bw, 0); /* frame_refs_short_signaling = 0 */
        }
        for (int i = 0; i < 7; i++) {
            bw_bits(&bw, 3, mapped_ref_idx[i] & 7u);
        }
        /*
         * AV1 Spec 5.9.2:
         * - When error_resilient_mode == 1 (including SWITCH_FRAME): call frame_size() + render_size()
         *   directly WITHOUT found_ref[0..6]!
         * - When error_resilient_mode == 0: call frame_size_with_refs() -> 7x found_ref=0 + frame_size() + render_size().
         */
        if (!err_resilient) {
            for (int i = 0; i < 7; i++) bw_bit(&bw, 0);
        }
        if (frame_size_override) {
            bw_bits(&bw, 16, pic->frame_width_minus1);
            bw_bits(&bw, 16, pic->frame_height_minus1);
        }
        bw_bit(&bw, use_superres ? 1u : 0u);
        if (use_superres) bw_bits(&bw, 3, (pic->superres_scale_denominator - 9u) & 7u);
        bw_bit(&bw, 0); /* render_and_frame_size_different = 0 */

        if (!pic->pic_info_fields.bits.force_integer_mv) {
            bw_bit(&bw, pic->pic_info_fields.bits.allow_high_precision_mv);
        }
        /* read_interpolation_filter() */
        if (pic->interp_filter == 4) {
            bw_bit(&bw, 1); /* is_filter_switchable = 1 */
        } else {
            bw_bit(&bw, 0);
            bw_bits(&bw, 2, pic->interp_filter & 3u);
        }
        bw_bit(&bw, pic->pic_info_fields.bits.is_motion_mode_switchable);
        if (!err_resilient && pic->seq_info_fields.fields.enable_order_hint) {
            bw_bit(&bw, pic->pic_info_fields.bits.use_ref_frame_mvs);
        }
    }

    if (!pic->pic_info_fields.bits.disable_cdf_update) {
        bw_bit(&bw, pic->pic_info_fields.bits.disable_frame_end_update_cdf);
    }

    /* tile_info() */
    int sb_shift = pic->seq_info_fields.fields.use_128x128_superblock ? 7 : 6;
    int sb_cols = (int)((coded_w + (1u << sb_shift) - 1u) >> sb_shift);
    int sb_rows = (int)((frame_h + (1u << sb_shift) - 1u) >> sb_shift);
    int max_tile_w_sb = 4096 >> sb_shift;
    int min_log2_cols = av1_tile_log2(max_tile_w_sb, sb_cols);
    int max_log2_cols = av1_tile_log2(1, sb_cols < 64 ? sb_cols : 64);
    int max_log2_rows = av1_tile_log2(1, sb_rows < 64 ? sb_rows : 64);
    int max_tile_area_sb = (4096 * 2304) >> (2 * sb_shift);
    int min_log2_tiles = av1_tile_log2(max_tile_area_sb, sb_cols * sb_rows);
    if (min_log2_cols > min_log2_tiles) min_log2_tiles = min_log2_cols;

    int tcols = pic->tile_cols ? pic->tile_cols : 1;
    int trows = pic->tile_rows ? pic->tile_rows : 1;
    int tile_cols_log2 = av1_tile_log2(1, tcols);
    int tile_rows_log2 = av1_tile_log2(1, trows);
    bool uniform = pic->pic_info_fields.bits.uniform_tile_spacing_flag != 0;
    if (uniform) {
        /* Find exact AV1 spec uniform (log2_cols, log2_rows) producing (tcols, trows) */
        int found_c = -1, found_r = -1;
        for (int c = min_log2_cols; c <= max_log2_cols; c++) {
            if (av1_uniform_tile_count(sb_cols, c) == tcols) { found_c = c; break; }
        }
        if (found_c >= 0) {
            int min_r = (min_log2_tiles > found_c) ? (min_log2_tiles - found_c) : 0;
            for (int r = min_r; r <= max_log2_rows; r++) {
                if (av1_uniform_tile_count(sb_rows, r) == trows) { found_r = r; break; }
            }
        }
        if (found_c >= 0 && found_r >= 0) {
            tile_cols_log2 = found_c;
            tile_rows_log2 = found_r;
        } else {
            uniform = false;
        }
    }

    bw_bit(&bw, uniform ? 1u : 0u);
    if (uniform) {
        int c = min_log2_cols;
        while (c < max_log2_cols) {
            if (c < tile_cols_log2) { bw_bit(&bw, 1); c++; }
            else { bw_bit(&bw, 0); break; }
        }
        int min_log2_rows = min_log2_tiles - tile_cols_log2;
        if (min_log2_rows < 0) min_log2_rows = 0;
        int r = min_log2_rows;
        while (r < max_log2_rows) {
            if (r < tile_rows_log2) { bw_bit(&bw, 1); r++; }
            else { bw_bit(&bw, 0); break; }
        }
    } else {
        int widest_sb = 0;
        int start_sb = 0;
        int actual_cols = 0;
        for (int i = 0; i < tcols && start_sb < sb_cols; i++) {
            int max_w = (sb_cols - start_sb) < max_tile_w_sb ? (sb_cols - start_sb) : max_tile_w_sb;
            int w_sb = (i < 63 && pic->width_in_sbs_minus_1[i] + 1 <= max_w)
                ? (int)pic->width_in_sbs_minus_1[i] + 1 : (sb_cols - start_sb);
            if (w_sb > max_w) w_sb = max_w;
            if (w_sb < 1) w_sb = 1;
            bw_ns(&bw, (uint32_t)max_w, (uint32_t)(w_sb - 1));
            start_sb += w_sb;
            if (w_sb > widest_sb) widest_sb = w_sb;
            actual_cols++;
        }
        while (start_sb < sb_cols) {
            int max_w = (sb_cols - start_sb) < max_tile_w_sb ? (sb_cols - start_sb) : max_tile_w_sb;
            bw_ns(&bw, (uint32_t)max_w, (uint32_t)(max_w - 1));
            start_sb += max_w;
            if (max_w > widest_sb) widest_sb = max_w;
            actual_cols++;
        }
        int max_area = (min_log2_tiles > 0) ? ((sb_rows * sb_cols) >> (min_log2_tiles + 1))
                                            : (sb_rows * sb_cols);
        int max_h_sb = max_area / (widest_sb > 0 ? widest_sb : 1);
        if (max_h_sb < 1) max_h_sb = 1;
        start_sb = 0;
        int actual_rows = 0;
        for (int i = 0; i < trows && start_sb < sb_rows; i++) {
            int max_h = (sb_rows - start_sb) < max_h_sb ? (sb_rows - start_sb) : max_h_sb;
            int h_sb = (i < 63 && pic->height_in_sbs_minus_1[i] + 1 <= max_h)
                ? (int)pic->height_in_sbs_minus_1[i] + 1 : (sb_rows - start_sb);
            if (h_sb > max_h) h_sb = max_h;
            if (h_sb < 1) h_sb = 1;
            bw_ns(&bw, (uint32_t)max_h, (uint32_t)(h_sb - 1));
            start_sb += h_sb;
            actual_rows++;
        }
        while (start_sb < sb_rows) {
            int max_h = (sb_rows - start_sb) < max_h_sb ? (sb_rows - start_sb) : max_h_sb;
            bw_ns(&bw, (uint32_t)max_h, (uint32_t)(max_h - 1));
            start_sb += max_h;
            actual_rows++;
        }
        tile_cols_log2 = av1_tile_log2(1, actual_cols);
        tile_rows_log2 = av1_tile_log2(1, actual_rows);
    }
    if (tile_cols_log2 > 0 || tile_rows_log2 > 0) {
        bw_bits(&bw, tile_cols_log2 + tile_rows_log2, pic->context_update_tile_id);
        bw_bits(&bw, 2, 3); /* tile_size_bytes_minus_1 = 3 -> 4-byte LE tile size */
    }

    /* quantization_params() */
    bool mono = (pic->profile != 1) && (pic->seq_info_fields.fields.mono_chrome != 0);
    bw_bits(&bw, 8, pic->base_qindex);
    write_delta_q(&bw, pic->y_dc_delta_q);
    if (!mono) {
        bool diff_uv = (pic->u_dc_delta_q != pic->v_dc_delta_q) || (pic->u_ac_delta_q != pic->v_ac_delta_q);
        bw_bit(&bw, diff_uv ? 1u : 0u);
        write_delta_q(&bw, pic->u_dc_delta_q);
        write_delta_q(&bw, pic->u_ac_delta_q);
        if (diff_uv) {
            write_delta_q(&bw, pic->v_dc_delta_q);
            write_delta_q(&bw, pic->v_ac_delta_q);
        }
    }
    bw_bit(&bw, pic->qmatrix_fields.bits.using_qmatrix);
    if (pic->qmatrix_fields.bits.using_qmatrix) {
        bw_bits(&bw, 4, pic->qmatrix_fields.bits.qm_y);
        bw_bits(&bw, 4, pic->qmatrix_fields.bits.qm_u);
        bw_bits(&bw, 4, pic->qmatrix_fields.bits.qm_v);
    }

    /* segmentation_params() */
    static const int kSegBits[8] = {8, 6, 6, 6, 6, 3, 0, 0};
    static const int kSegSigned[8] = {1, 1, 1, 1, 1, 0, 0, 0};
    bw_bit(&bw, pic->seg_info.segment_info_fields.bits.enabled);
    if (pic->seg_info.segment_info_fields.bits.enabled) {
        bool upd_map = true, temp_upd = false, upd_data = true;
        if (eff_primary_ref != 7u) {
            upd_map = pic->seg_info.segment_info_fields.bits.update_map != 0;
            bw_bit(&bw, upd_map ? 1u : 0u);
            if (upd_map) {
                temp_upd = pic->seg_info.segment_info_fields.bits.temporal_update != 0;
                bw_bit(&bw, temp_upd ? 1u : 0u);
            }
            upd_data = pic->seg_info.segment_info_fields.bits.update_data != 0;
            bw_bit(&bw, upd_data ? 1u : 0u);
        }
        (void)temp_upd;
        if (upd_data) {
            for (int i = 0; i < 8; i++) {
                for (int j = 0; j < 8; j++) {
                    bool en = (pic->seg_info.feature_mask[i] & (1u << j)) != 0;
                    bw_bit(&bw, en ? 1u : 0u);
                    if (en && kSegBits[j] > 0) {
                        if (kSegSigned[j]) bw_su(&bw, kSegBits[j] + 1, pic->seg_info.feature_data[i][j]);
                        else bw_bits(&bw, kSegBits[j], (uint32_t)pic->seg_info.feature_data[i][j]);
                    }
                }
            }
        }
    }

    /* delta_q_params() & delta_lf_params() */
    bool delta_q_present = false;
    if (pic->base_qindex > 0) {
        delta_q_present = pic->mode_control_fields.bits.delta_q_present_flag != 0;
        bw_bit(&bw, delta_q_present ? 1u : 0u);
        if (delta_q_present) {
            bw_bits(&bw, 2, pic->mode_control_fields.bits.log2_delta_q_res);
        }
    }
    if (delta_q_present && !pic->pic_info_fields.bits.allow_intrabc) {
        bool dlf = pic->mode_control_fields.bits.delta_lf_present_flag != 0;
        bw_bit(&bw, dlf ? 1u : 0u);
        if (dlf) {
            bw_bits(&bw, 2, pic->mode_control_fields.bits.log2_delta_lf_res);
            bw_bit(&bw, pic->mode_control_fields.bits.delta_lf_multi);
        }
    }

    /* AV1 Spec 5.9.2 exact CodedLossless across all 8 segments */
    bool coded_lossless = (pic->y_dc_delta_q == 0 &&
                           pic->u_dc_delta_q == 0 && pic->u_ac_delta_q == 0 &&
                           pic->v_dc_delta_q == 0 && pic->v_ac_delta_q == 0);
    if (coded_lossless) {
        if (!pic->seg_info.segment_info_fields.bits.enabled) {
            coded_lossless = (pic->base_qindex == 0);
        } else {
            for (int seg_id = 0; seg_id < 8; seg_id++) {
                int q = (int)pic->base_qindex;
                if (pic->seg_info.feature_mask[seg_id] & 1u) {
                    q += (int)pic->seg_info.feature_data[seg_id][0];
                    if (q < 0) q = 0;
                    if (q > 255) q = 255;
                }
                if (q != 0) {
                    coded_lossless = false;
                    break;
                }
            }
        }
    }
    bool all_lossless = coded_lossless && (coded_w == frame_w);

    /* loop_filter_params() */
    if (!coded_lossless && !pic->pic_info_fields.bits.allow_intrabc) {
        bw_bits(&bw, 6, pic->filter_level[0]);
        bw_bits(&bw, 6, pic->filter_level[1]);
        if (!mono && (pic->filter_level[0] || pic->filter_level[1])) {
            bw_bits(&bw, 6, pic->filter_level_u);
            bw_bits(&bw, 6, pic->filter_level_v);
        }
        bw_bits(&bw, 3, pic->loop_filter_info_fields.bits.sharpness_level);
        bw_bit(&bw, pic->loop_filter_info_fields.bits.mode_ref_delta_enabled);
        if (pic->loop_filter_info_fields.bits.mode_ref_delta_enabled) {
            bw_bit(&bw, pic->loop_filter_info_fields.bits.mode_ref_delta_update);
            if (pic->loop_filter_info_fields.bits.mode_ref_delta_update) {
                for (int i = 0; i < 8; i++) {
                    bw_bit(&bw, 1);
                    bw_su(&bw, 7, pic->ref_deltas[i]);
                }
                for (int i = 0; i < 2; i++) {
                    bw_bit(&bw, 1);
                    bw_su(&bw, 7, pic->mode_deltas[i]);
                }
            }
        }
    }

    /* cdef_params() */
    if (!coded_lossless && !pic->pic_info_fields.bits.allow_intrabc && pic->seq_info_fields.fields.enable_cdef) {
        bw_bits(&bw, 2, pic->cdef_damping_minus_3 & 3u);
        bw_bits(&bw, 2, pic->cdef_bits & 3u);
        int n_cdef = 1 << (pic->cdef_bits & 3u);
        for (int i = 0; i < n_cdef; i++) {
            uint8_t yp = (pic->cdef_y_strengths[i] >> 2) & 0xfu;
            uint8_t ys = pic->cdef_y_strengths[i] & 0x3u;
            bw_bits(&bw, 4, yp);
            bw_bits(&bw, 2, ys);
            if (!mono) {
                uint8_t uvp = (pic->cdef_uv_strengths[i] >> 2) & 0xfu;
                uint8_t uvs = pic->cdef_uv_strengths[i] & 0x3u;
                bw_bits(&bw, 4, uvp);
                bw_bits(&bw, 2, uvs);
            }
        }
    }

    /* Subsampling flags matching emitted color_config() */
    bool sub_x = true, sub_y = true;
    if (mono) {
        sub_x = true; sub_y = true;
    } else if (pic->profile == 1) {
        sub_x = false; sub_y = false;
    } else if (pic->profile == 2) {
        if (pic->bit_depth_idx == 2) {
            sub_x = pic->seq_info_fields.fields.subsampling_x != 0;
            sub_y = sub_x && (pic->seq_info_fields.fields.subsampling_y != 0);
        } else {
            sub_x = true; sub_y = false;
        }
    }

    /* lr_params() */
    if (!all_lossless && !pic->pic_info_fields.bits.allow_intrabc) {
        static const uint8_t kLrRemap[4] = {0, 2, 3, 1}; /* inverse of Remap_Lr_Type={NONE,SWITCHABLE,WIENER,SGRPROJ} */
        uint8_t lr_y = pic->loop_restoration_fields.bits.yframe_restoration_type;
        uint8_t lr_u = pic->loop_restoration_fields.bits.cbframe_restoration_type;
        uint8_t lr_v = pic->loop_restoration_fields.bits.crframe_restoration_type;
        bw_bits(&bw, 2, kLrRemap[lr_y & 3u]);
        if (!mono) {
            bw_bits(&bw, 2, kLrRemap[lr_u & 3u]);
            bw_bits(&bw, 2, kLrRemap[lr_v & 3u]);
        }
        bool uses_lr = (lr_y != 0) || (!mono && (lr_u != 0 || lr_v != 0));
        if (uses_lr) {
            uint8_t shift = pic->loop_restoration_fields.bits.lr_unit_shift;
            if (pic->seq_info_fields.fields.use_128x128_superblock) {
                bw_bit(&bw, shift > 1 ? 1u : 0u);
            } else {
                bw_bit(&bw, shift >= 1 ? 1u : 0u);
                if (shift >= 1) bw_bit(&bw, shift >= 2 ? 1u : 0u);
            }
            if (!mono && sub_x && sub_y && (lr_u != 0 || lr_v != 0)) {
                bw_bit(&bw, pic->loop_restoration_fields.bits.lr_uv_shift);
            }
        }
    }

    /* read_tx_mode() */
    if (!coded_lossless) {
        bw_bit(&bw, (pic->mode_control_fields.bits.tx_mode == 2) ? 1u : 0u);
    }

    /* frame_reference_mode() */
    if (!intra_only) {
        bw_bit(&bw, pic->mode_control_fields.bits.reference_select);
    }

    /* skip_mode_params() */
    if (av1_compute_skip_mode_allowed(pic, mapped_ref_idx, st->iris_slot_order_hint)) {
        bw_bit(&bw, pic->mode_control_fields.bits.skip_mode_present);
    }

    /* allow_warped_motion */
    if (!intra_only && !err_resilient) {
        bw_bit(&bw, pic->pic_info_fields.bits.allow_warped_motion);
    }

    /* reduced_tx_set */
    bw_bit(&bw, pic->mode_control_fields.bits.reduced_tx_set_used);

    /* global_motion_params() (AV1 Spec 5.9.24 + 5.9.25) */
    int32_t cur_gm[7][6];
    av1_reset_gm_defaults(cur_gm);
    if (!intra_only) {
        int32_t prev_gm[7][6];
        if (eff_primary_ref < 7u) {
            uint8_t pslot = mapped_ref_idx[eff_primary_ref] & 7u;
            if (st->iris_slot_gm_valid[pslot]) {
                memcpy(prev_gm, st->iris_slot_gm_params[pslot], sizeof(prev_gm));
            } else {
                av1_reset_gm_defaults(prev_gm);
            }
        } else {
            av1_reset_gm_defaults(prev_gm);
        }

        bool allow_hp = pic->pic_info_fields.bits.allow_high_precision_mv != 0;
        for (int r = 0; r < 7; r++) {
            const VAWarpedMotionParamsAV1 *gm = &pic->wm[r];
            int t = gm->invalid ? VAAV1TransformationIdentity : (int)gm->wmtype;
            if (t == VAAV1TransformationIdentity) {
                bw_bit(&bw, 0); /* is_global = 0 */
            } else {
                bw_bit(&bw, 1); /* is_global = 1 */
                if (t == VAAV1TransformationRotzoom) {
                    bw_bit(&bw, 1); /* is_rot_zoom = 1 */
                } else {
                    bw_bit(&bw, 0); /* is_rot_zoom = 0 */
                    bw_bit(&bw, (t == VAAV1TransformationTranslation) ? 1u : 0u); /* is_translation */
                }
                if (t >= VAAV1TransformationRotzoom) {
                    write_gm_param(&bw, t, 2, gm->wmmat[2], prev_gm[r][2], allow_hp, &cur_gm[r][2]);
                    write_gm_param(&bw, t, 3, gm->wmmat[3], prev_gm[r][3], allow_hp, &cur_gm[r][3]);
                    if (t == VAAV1TransformationAffine) {
                        write_gm_param(&bw, t, 4, gm->wmmat[4], prev_gm[r][4], allow_hp, &cur_gm[r][4]);
                        write_gm_param(&bw, t, 5, gm->wmmat[5], prev_gm[r][5], allow_hp, &cur_gm[r][5]);
                    } else {
                        /* AV1 Spec 5.9.24 ROTZOOM derived params */
                        cur_gm[r][4] = -cur_gm[r][3];
                        cur_gm[r][5] = cur_gm[r][2];
                    }
                }
                write_gm_param(&bw, t, 0, gm->wmmat[0], prev_gm[r][0], allow_hp, &cur_gm[r][0]);
                write_gm_param(&bw, t, 1, gm->wmmat[1], prev_gm[r][1], allow_hp, &cur_gm[r][1]);
            }
        }
    }

    /* film_grain_params() (AV1 Spec 5.9.30) */
    if (pic->seq_info_fields.fields.film_grain_params_present && actual_show_frame) {
        const VAFilmGrainStructAV1 *fg = &pic->film_grain_info;
        bool apply = fg->film_grain_info_fields.bits.apply_grain != 0;
        bw_bit(&bw, apply ? 1u : 0u);
        if (apply) {
            bw_bits(&bw, 16, fg->grain_seed);
            if (frame_type == 1 || frame_type == 3) bw_bit(&bw, 1); /* update_grain = 1 */
            bw_bits(&bw, 4, fg->num_y_points);
            for (int i = 0; i < fg->num_y_points && i < 14; i++) {
                bw_bits(&bw, 8, fg->point_y_value[i]);
                bw_bits(&bw, 8, fg->point_y_scaling[i]);
            }
            bool cfl = false;
            if (!mono) {
                cfl = fg->film_grain_info_fields.bits.chroma_scaling_from_luma != 0;
                bw_bit(&bw, cfl ? 1u : 0u);
            }
            int ncb = 0, ncr = 0;
            if (!mono && !cfl && !(sub_x && sub_y && fg->num_y_points == 0)) {
                ncb = fg->num_cb_points;
                ncr = fg->num_cr_points;
                bw_bits(&bw, 4, (uint32_t)ncb);
                for (int i = 0; i < ncb && i < 10; i++) {
                    bw_bits(&bw, 8, fg->point_cb_value[i]);
                    bw_bits(&bw, 8, fg->point_cb_scaling[i]);
                }
                bw_bits(&bw, 4, (uint32_t)ncr);
                for (int i = 0; i < ncr && i < 10; i++) {
                    bw_bits(&bw, 8, fg->point_cr_value[i]);
                    bw_bits(&bw, 8, fg->point_cr_scaling[i]);
                }
            }
            bw_bits(&bw, 2, fg->film_grain_info_fields.bits.grain_scaling_minus_8);
            int lag = (int)fg->film_grain_info_fields.bits.ar_coeff_lag;
            bw_bits(&bw, 2, (uint32_t)lag);
            int npos_y = 2 * lag * (lag + 1);
            if (fg->num_y_points > 0) {
                for (int i = 0; i < npos_y && i < 24; i++)
                    bw_bits(&bw, 8, (uint32_t)(fg->ar_coeffs_y[i] + 128));
            }
            int npos_uv = npos_y + (fg->num_y_points > 0 ? 1 : 0);
            if (cfl || ncb > 0) {
                for (int i = 0; i < npos_uv && i < 25; i++)
                    bw_bits(&bw, 8, (uint32_t)(fg->ar_coeffs_cb[i] + 128));
            }
            if (cfl || ncr > 0) {
                for (int i = 0; i < npos_uv && i < 25; i++)
                    bw_bits(&bw, 8, (uint32_t)(fg->ar_coeffs_cr[i] + 128));
            }
            bw_bits(&bw, 2, fg->film_grain_info_fields.bits.ar_coeff_shift_minus_6);
            bw_bits(&bw, 2, fg->film_grain_info_fields.bits.grain_scale_shift);
            if (ncb > 0) {
                bw_bits(&bw, 8, fg->cb_mult);
                bw_bits(&bw, 8, fg->cb_luma_mult);
                bw_bits(&bw, 9, fg->cb_offset);
            }
            if (ncr > 0) {
                bw_bits(&bw, 8, fg->cr_mult);
                bw_bits(&bw, 8, fg->cr_luma_mult);
                bw_bits(&bw, 9, fg->cr_offset);
            }
            bw_bit(&bw, fg->film_grain_info_fields.bits.overlap_flag);
            bw_bit(&bw, fg->film_grain_info_fields.bits.clip_to_restricted_range);
        }
    }

    /* byte_alignment() between frame_header and tile_group_obu in OBU_FRAME */
    bw_align_zero(&bw);

    /* Tile group OBU from captured raster-sorted tiles */
    int ntiles = pf->ntiles;
    int total_tiles = tcols * trows;
    if (total_tiles > 1) {
        if (ntiles == total_tiles) {
            bw_bit(&bw, 0); /* tile_start_and_end_present_flag = 0 (all tiles 0..total_tiles-1) */
        } else {
            int tile_bits = tile_cols_log2 + tile_rows_log2;
            uint32_t tg_start = (uint32_t)pf->tiles[0].row * (uint32_t)tcols + pf->tiles[0].col;
            uint32_t tg_end   = (uint32_t)pf->tiles[ntiles - 1].row * (uint32_t)tcols + pf->tiles[ntiles - 1].col;
            bw_bit(&bw, 1); /* tile_start_and_end_present_flag = 1 */
            bw_bits(&bw, tile_bits, tg_start);
            bw_bits(&bw, tile_bits, tg_end);
        }
        bw_align_zero(&bw);
    }

    for (int idx = 0; idx < ntiles; idx++) {
        if (idx < ntiles - 1) {
            uint32_t sz_m1 = pf->tiles[idx].size > 0 ? (pf->tiles[idx].size - 1u) : 0u;
            uint8_t le4[4] = {
                (uint8_t)(sz_m1 & 0xffu),
                (uint8_t)((sz_m1 >> 8) & 0xffu),
                (uint8_t)((sz_m1 >> 16) & 0xffu),
                (uint8_t)((sz_m1 >> 24) & 0xffu),
            };
            bw_put_bytes_aligned(&bw, le4, 4);
        }
        bw_put_bytes_aligned(&bw, pf->tile_data.data + pf->tiles[idx].offset, pf->tiles[idx].size);
    }

    emit_obu(out, 6 /* OBU_FRAME */, bw.buf.data, bw.buf.len);
    bw_free(&bw);

    if (append_sef_for_hidden_key) {
        uint8_t slot = 0;
        while (slot < 7 && !(refresh_flags & (1u << slot))) slot++;
        /* OBU_FRAME_HEADER: show_existing_frame=1, frame_to_show_map_idx(3)=slot, trailing 1000 */
        uint8_t sef_byte = (uint8_t)(0x80u | ((slot & 7u) << 4) | 0x08u);
        emit_obu(out, 3 /* OBU_FRAME_HEADER */, &sef_byte, 1);
    }

    /* Update exact 1:1 Iris3 DPB slot state only when committing to DPB */
    if (commit_dpb && refresh_flags != 0) {
        for (int k = 0; k < 8; k++) {
            if (refresh_flags & (1u << k)) {
                st->iris_slot_surf[k] = ref_surf;
                st->iris_slot_order_hint[k] = pic->order_hint;
                memcpy(st->iris_slot_gm_params[k], cur_gm, sizeof(cur_gm));
                st->iris_slot_gm_valid[k] = true;
            }
        }
    }

    return !out->error && out->len > 0;
}
