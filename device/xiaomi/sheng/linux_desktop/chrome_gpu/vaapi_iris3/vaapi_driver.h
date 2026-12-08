#ifndef SHENG_VAAPI_DRIVER_H
#define SHENG_VAAPI_DRIVER_H

#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <va/va.h>
#include <va/va_backend.h>
#include <va/va_backend_vpp.h>
#include <va/va_dec_av1.h>
#include <va/va_dec_hevc.h>
#include <va/va_dec_vp9.h>
#include <va/va_drmcommon.h>
#include <va/va_enc_h264.h>
#include <va/va_enc_hevc.h>
#include <va/va_vpp.h>

#include "bitstream.h"
#include "iris3_v4l2.h"
#include "vk_blit.h"

#define MAX_CONFIGS   256
#define MAX_CONTEXTS   64
#define MAX_SURFACES  512
#define MAX_BUFFERS  2048
#define MAX_IMAGES    256

#define MAX_PENDING_SLICES 256

typedef struct {
    bool in_use;
    VAProfile profile;
    VAEntrypoint entrypoint;
    VAConfigAttrib attribs[16];
    int num_attribs;
    uint32_t rc_mode;
    uint32_t rt_format;
} ShengConfig;

typedef struct ShengContext ShengContext;

typedef struct {
    bool in_use;
    VASurfaceID id;
    uint32_t width;
    uint32_t height;
    uint32_t rt_format;
    uint32_t fourcc;      /* VA_FOURCC_NV12 or VA_FOURCC_P010 */

    int dmabuf_fd;        /* active backing dmabuf (owned, imported, or pinned V4L2 cap slot) */
    uint64_t dmabuf_ino;  /* kernel dma_buf inode for implicit cross-surface sync */
    bool dmabuf_owned;    /* close(dmabuf_fd) on release */
    bool imported_ext;    /* imported via DRM_PRIME_2 (close on destroy) */
    bool exported;        /* externally exported via vaExportSurfaceHandle (must write in-place!) */
    bool p010_downgraded; /* created as P010, downgraded to NV12 for ANGLE export */
    uint64_t use_order;   /* monotonic sequence for bounded P010-downgrade recycling */
    uint32_t dmabuf_size;
    uint32_t stride;
    uint32_t aligned_h;
    uint32_t uv_offset;
    uint32_t crop_w;
    uint32_t crop_h;

    /* V4L2 zero-copy capture slot tracking */
    ShengContext *dec_ctx;
    int v4l2_cap_slot;
    uint32_t submitted_seq;
    uint32_t decoded_seq;
    bool hidden_done;     /* true when frame produced 0 bytes (altref/non-display) */
    uint64_t pin_order;   /* monotonic counter for LRU slot reclamation */
    uint64_t pending_gpu_seq; /* async vk_blit sequence protecting s->dmabuf_fd */
} ShengSurface;

typedef struct {
    bool in_use;
    VABufferID id;
    VAContextID ctx_id;
    VABufferType type;
    uint32_t size;
    uint32_t num_elements;
    uint8_t *data;
    size_t alloc_size;

    /* For VAImageBufferType mapped directly to a surface dmabuf */
    bool is_derived_image;
    VASurfaceID derived_surface_id;
    void *mapped_ptr;
    size_t mapped_len;
    int mapped_fd;

    /* For VAEncCodedBufferType */
    VACodedBufferSegment coded_seg;
    uint8_t *coded_data;
    size_t coded_cap;
    size_t coded_len;
    bool coded_keyframe;
} ShengBuffer;

typedef struct {
    bool in_use;
    VAImageID id;
    VAImage image;
    bool derived;
    VASurfaceID derived_surface;
} ShengImage;

/* Per-codec synthesis state */
typedef struct {
    bool sps_sent;
    uint8_t last_sps_key[64];
    uint8_t last_pps_key[64];
    bool pps_sent;
    uint32_t last_pps_id;
    uint32_t last_l0_def;
    uint32_t last_l1_def;
} H264SynthState;

typedef struct {
    bool headers_sent;
    uint8_t last_hdr_key[128];
} HevcSynthState;

typedef struct {
    uint32_t offset;
    uint32_t size;
    uint16_t row;
    uint16_t col;
} Av1PendingTile;

typedef struct {
    bool valid;
    bool displayed;
    VADecPictureParameterBufferAV1 pic;
    VASurfaceID target_id;
    VASurfaceID ref_surf;
    VASurfaceID display_target_id;
    Av1PendingTile tiles[1024];
    int ntiles;
    ByteBuf tile_data;
} Av1PendingFrame;

typedef struct {
    bool seq_sent;
    uint8_t last_seq_key[32];
    uint32_t seq_max_w;
    uint32_t seq_max_h;
    /* Direct 1:1 Iris3 8-slot DPB tracking matching VA ref_frame_map[0..7] */
    VASurfaceID iris_slot_surf[8];
    uint8_t iris_slot_order_hint[8];
    int32_t iris_slot_gm_params[8][7][6];
    bool iris_slot_gm_valid[8];
    Av1PendingFrame pending;
} Av1SynthState;

struct ShengContext {
    bool in_use;
    VAContextID id;
    VAConfigID config_id;
    VAProfile profile;
    VAEntrypoint entrypoint;
    uint32_t width;
    uint32_t height;
    uint32_t rt_format;

    Iris3Dec *dec;
    Iris3Enc *enc;

    /* Active picture submission state (between vaBeginPicture and vaEndPicture) */
    bool in_picture;
    VASurfaceID cur_target;
    VABufferID pic_param_buf;
    VABufferID iq_matrix_buf;
    VABufferID vpp_param_buf;
    VABufferID slice_param_bufs[MAX_PENDING_SLICES];
    VABufferID slice_data_bufs[MAX_PENDING_SLICES];
    int num_slice_param_bufs;
    int num_slice_data_bufs;

    /* Encode state */
    VABufferID enc_seq_buf;
    VABufferID enc_pic_buf;
    VABufferID enc_slice_buf;
    VABufferID enc_misc_bufs[16];
    int num_enc_misc_bufs;
    uint32_t enc_bitrate;
    uint32_t enc_fps_num;
    uint32_t enc_fps_den;
    uint32_t enc_gop;
    bool enc_params_dirty;
    uint8_t *enc_bs_tmp;
    size_t enc_bs_tmp_cap;

    H264SynthState h264;
    HevcSynthState hevc;
    Av1SynthState av1;
    ByteBuf bs_buf;
};

typedef struct {
    pthread_mutex_t lock;
    int drm_fd;
    int heap_fd;
    uint64_t pin_seq;
    uint64_t surf_seq;
    ShengVkBlit *vk_blit;
    bool vk_blit_tried;

    ShengConfig configs[MAX_CONFIGS];
    ShengContext contexts[MAX_CONTEXTS];
    ShengSurface surfaces[MAX_SURFACES];
    ShengBuffer buffers[MAX_BUFFERS];
    ShengImage images[MAX_IMAGES];
} ShengDriver;

/* Debug logging controlled by SHENG_VA_DEBUG=1 */
int sheng_va_debug_enabled(void);
void sheng_va_log(const char *fmt, ...);

/* Codec synthesizers: build frame bitstream into ctx->bs_buf */
bool synth_h264_frame(ShengDriver *drv, ShengContext *ctx, ByteBuf *out);
bool synth_hevc_frame(ShengDriver *drv, ShengContext *ctx, ByteBuf *out);
bool synth_vp9_frame(ShengDriver *drv, ShengContext *ctx, ByteBuf *out, bool *is_hidden);
bool av1_capture_pending(ShengDriver *drv, ShengContext *ctx, Av1PendingFrame *dst);
bool synth_av1_serialize(ShengContext *ctx, const Av1PendingFrame *pf,
                         uint8_t refresh_flags, bool emit_show_frame,
                         bool commit_dpb, ByteBuf *out);
void av1_synth_cleanup(Av1SynthState *st);
bool sheng_vpp_process(ShengSurface *src, ShengSurface *dst,
                       const VAProcPipelineParameterBuffer *param);
void sheng_p010_to_nv12_planes(const uint8_t *src_y, uint32_t src_stride, const uint8_t *src_uv,
                               uint8_t *dst_y, uint32_t dst_stride, uint8_t *dst_uv,
                               uint32_t w, uint32_t h);

/* Helpers to look up buffers/surfaces while drv->lock is held */
ShengBuffer *drv_find_buffer(ShengDriver *drv, VABufferID id);
ShengSurface *drv_find_surface(ShengDriver *drv, VASurfaceID id);

#endif /* SHENG_VAAPI_DRIVER_H */
