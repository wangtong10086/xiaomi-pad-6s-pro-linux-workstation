#ifndef SHENG_IRIS3_V4L2_H
#define SHENG_IRIS3_V4L2_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <linux/videodev2.h>

#define IRIS3_MAX_OUT_BUFS 8
#define IRIS3_MAX_CAP_BUFS 32
#define IRIS3_SCRATCH_SLOTS 8
#define IRIS3_CAP_SLOT_DIRECT_HIT  (-2)
#define IRIS3_CAP_SLOT_DIRECT_MISS (-3)

#ifndef V4L2_PIX_FMT_AV1
#define V4L2_PIX_FMT_AV1 v4l2_fourcc('A', 'V', '1', '0')
#endif
#ifndef V4L2_PIX_FMT_P010
#define V4L2_PIX_FMT_P010 v4l2_fourcc('P', '0', '1', '0')
#endif

/* Qualcomm msm_vidc custom controls (probed on SM8550 Iris3 /dev/video32) */
#define MSM_VIDC_CID_DISPLAY_DELAY         0x00990b8d
#define MSM_VIDC_CID_DISPLAY_DELAY_ENABLE  0x00990b8e
#define MSM_VIDC_CID_LOWLATENCY_MODE       0x00992003
#define MSM_VIDC_CID_FRAME_RATE            0x00992005
#define MSM_VIDC_CID_OPERATING_RATE        0x00992006

/* Shared DMA-BUF helper */
int sheng_dmabuf_alloc(int heap_fd, size_t size);
void sheng_dmabuf_sync(int fd, uint64_t flags);

typedef struct Iris3Dec Iris3Dec;
typedef struct Iris3Enc Iris3Enc;

/* Callback invoked when a capture frame is dequeued for surface_id */
typedef void (*iris3_frame_cb_t)(void *user, uint32_t surface_id, uint32_t seq,
                                 int cap_slot, int dmabuf_fd, uint32_t size,
                                 uint32_t stride, uint32_t aligned_h,
                                 uint32_t crop_w, uint32_t crop_h,
                                 uint32_t fourcc, uint32_t bytesused);

/* Callback asking owner to release oldest pinned capture slot if pool is low */
typedef bool (*iris3_reclaim_cb_t)(void *user, Iris3Dec *dec);

/* Callback invoked right before capture dmabuf fds are closed (for GPU cache eviction) */
typedef void (*iris3_cap_evict_cb_t)(void *user, Iris3Dec *dec);

struct Iris3Dec {
    int fd;
    int heap_fd;
    uint32_t codec_fourcc;
    uint32_t pix_fourcc;      /* V4L2_PIX_FMT_NV12 or V4L2_PIX_FMT_P010 */
    uint32_t init_w, init_h;

    bool out_use_mmap;
    uint32_t out_count;
    size_t out_buf_size;
    int out_fds[IRIS3_MAX_OUT_BUFS];
    void *out_ptrs[IRIS3_MAX_OUT_BUFS];
    size_t out_mmap_len[IRIS3_MAX_OUT_BUFS];
    bool out_queued[IRIS3_MAX_OUT_BUFS];

    bool cap_started;
    uint32_t cap_count;
    uint32_t cap_min_bufs;
    size_t cap_buf_size;
    uint32_t cap_stride;
    uint32_t cap_aligned_h;
    uint32_t cap_crop_w;
    uint32_t cap_crop_h;
    uint32_t cap_fourcc;
    int cap_fds[IRIS3_MAX_CAP_BUFS];
    uint64_t cap_inos[IRIS3_MAX_CAP_BUFS];
    bool cap_in_v4l2[IRIS3_MAX_CAP_BUFS];
    bool cap_pinned[IRIS3_MAX_CAP_BUFS];
    uint32_t cap_queued_cnt;

    /* Zero-copy direct CAPTURE -> VA surface mode (default ON unless SHENG_VA_DIRECT_CAPTURE=0) */
    bool direct_mode;
    uint32_t direct_max_slots;
    uint32_t scratch_first;
    uint64_t direct_slot_ino[IRIS3_MAX_CAP_BUFS];
    uint64_t direct_slot_lru[IRIS3_MAX_CAP_BUFS];
    uint64_t direct_lru_clk;
    bool cap_slot_is_direct[IRIS3_MAX_CAP_BUFS];
    int cap_slot_direct_fd[IRIS3_MAX_CAP_BUFS];
    uint64_t cap_slot_direct_ino[IRIS3_MAX_CAP_BUFS];
    uint32_t cap_slot_direct_sid[IRIS3_MAX_CAP_BUFS];
    int queued_cap_slot;
    int queued_cap_fd;
    uint64_t queued_cap_ino;
    bool queued_cap_is_direct;
    uint32_t inflight_visible;
    uint32_t reorder_stalls;

    /* Pending direct target metadata for initial frame or mid-stream ABR DRC */
    bool pend_valid;
    int pend_direct_fd;
    uint64_t pend_direct_ino;
    uint32_t pend_direct_sid;
    uint32_t pend_direct_seq;
    uint32_t pend_direct_size;
    uint32_t pend_direct_stride;
    uint32_t pend_direct_ah;
    uint32_t pend_direct_fourcc;
    bool pend_is_visible;

    uint64_t stat_direct_hits;
    uint64_t stat_fallback_copies;

    uint32_t submit_seq;
    bool eos_flushing;

    iris3_frame_cb_t frame_cb;
    iris3_reclaim_cb_t reclaim_cb;
    iris3_cap_evict_cb_t evict_cb;
    void *cb_user;
};

Iris3Dec *iris3_dec_create(int heap_fd, uint32_t codec_fourcc, uint32_t pix_fourcc,
                           uint32_t width, uint32_t height,
                           iris3_frame_cb_t frame_cb, iris3_reclaim_cb_t reclaim_cb,
                           iris3_cap_evict_cb_t evict_cb, void *cb_user);
void iris3_dec_destroy(Iris3Dec *d);
int iris3_dec_submit(Iris3Dec *d, const uint8_t *bs, size_t bs_len,
                     uint32_t surface_id, uint32_t *out_seq);
int iris3_dec_submit_direct(Iris3Dec *d, const uint8_t *bs, size_t bs_len,
                            uint32_t surface_id, bool is_hidden,
                            int target_fd, uint64_t target_ino,
                            uint32_t target_size, uint32_t target_stride,
                            uint32_t target_ah, uint32_t target_v4l2_fourcc,
                            uint32_t *out_seq);
void iris3_dec_forget_ino(Iris3Dec *d, uint64_t ino);
int iris3_dec_poll_drain(Iris3Dec *d, int timeout_ms);
int iris3_dec_flush(Iris3Dec *d);
void iris3_dec_release_slot(Iris3Dec *d, int slot);

/* ---- Encoder (/dev/video33) ---- */
struct Iris3Enc {
    int fd;
    int heap_fd;
    uint32_t codec_fourcc;   /* V4L2_PIX_FMT_H264 or V4L2_PIX_FMT_HEVC */
    uint32_t width, height;
    uint32_t stride, aligned_h;
    size_t out_buf_size;
    size_t cap_buf_size;

    uint32_t out_count;
    int out_fds[IRIS3_MAX_OUT_BUFS];
    bool out_queued[IRIS3_MAX_OUT_BUFS];

    uint32_t cap_count;
    int cap_fds[IRIS3_MAX_OUT_BUFS];
    bool cap_queued[IRIS3_MAX_OUT_BUFS];

    uint32_t bitrate;
    uint32_t fps_num, fps_den;
    uint32_t gop_size;
    int h264_profile;
    int h264_level;
    int rc_mode;             /* 0=VBR, 1=CBR, 2=CQ */
    bool started;
    uint32_t frame_idx;
};

Iris3Enc *iris3_enc_create(int heap_fd, uint32_t codec_fourcc,
                           uint32_t width, uint32_t height,
                           uint32_t bitrate, uint32_t fps_num, uint32_t fps_den,
                           uint32_t gop_size, int profile, int rc_mode);
void iris3_enc_destroy(Iris3Enc *e);
void iris3_enc_update_params(Iris3Enc *e, uint32_t bitrate, uint32_t fps_num, uint32_t fps_den);
int iris3_enc_encode_frame(Iris3Enc *e, int src_dmabuf_fd, size_t src_size,
                           uint32_t src_stride, uint32_t src_uv_offset,
                           bool force_idr, uint8_t *dst_bs, size_t dst_cap,
                           size_t *out_len, bool *out_is_keyframe);

#endif /* SHENG_IRIS3_V4L2_H */
