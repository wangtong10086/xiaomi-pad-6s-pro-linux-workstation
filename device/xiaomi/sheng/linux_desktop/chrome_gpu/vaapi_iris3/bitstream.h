#ifndef SHENG_BITSTREAM_H
#define SHENG_BITSTREAM_H

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* ---- Growable byte buffer ---- */
typedef struct {
    uint8_t *data;
    size_t len;
    size_t cap;
    bool error;
} ByteBuf;

static inline void bb_init(ByteBuf *b, size_t initial_cap) {
    memset(b, 0, sizeof(*b));
    if (initial_cap > 0) {
        b->data = (uint8_t *)malloc(initial_cap);
        if (b->data) b->cap = initial_cap;
        else b->error = true;
    }
}

static inline void bb_free(ByteBuf *b) {
    free(b->data);
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
    b->error = false;
}

static inline void bb_reset(ByteBuf *b) {
    b->len = 0;
    b->error = false;
}

static inline bool bb_reserve(ByteBuf *b, size_t extra) {
    if (b->error) return false;
    if (b->len + extra <= b->cap) return true;
    size_t ncap = b->cap ? b->cap * 2 : 4096;
    while (ncap < b->len + extra) ncap *= 2;
    uint8_t *nd = (uint8_t *)realloc(b->data, ncap);
    if (!nd) {
        b->error = true;
        return false;
    }
    b->data = nd;
    b->cap = ncap;
    return true;
}

static inline void bb_put_u8(ByteBuf *b, uint8_t v) {
    if (!bb_reserve(b, 1)) return;
    b->data[b->len++] = v;
}

static inline void bb_put_bytes(ByteBuf *b, const uint8_t *src, size_t n) {
    if (n == 0) return;
    if (!bb_reserve(b, n)) return;
    memcpy(b->data + b->len, src, n);
    b->len += n;
}

static inline void bb_put_le32(ByteBuf *b, uint32_t v) {
    uint8_t tmp[4] = {
        (uint8_t)(v & 0xff),
        (uint8_t)((v >> 8) & 0xff),
        (uint8_t)((v >> 16) & 0xff),
        (uint8_t)((v >> 24) & 0xff),
    };
    bb_put_bytes(b, tmp, 4);
}

static inline void bb_put_leb128(ByteBuf *b, uint64_t val) {
    do {
        uint8_t byte = (uint8_t)(val & 0x7f);
        val >>= 7;
        if (val != 0) byte |= 0x80;
        bb_put_u8(b, byte);
    } while (val != 0);
}

/* Append Annex-B start code 00 00 00 01 + header bytes + RBSP with 0x00 0x00 0x03 escaping */
static inline void bb_put_annexb_nal(ByteBuf *b, const uint8_t *hdr, size_t hdr_len,
                                     const uint8_t *rbsp, size_t rbsp_len) {
    static const uint8_t sc[4] = {0, 0, 0, 1};
    bb_put_bytes(b, sc, 4);
    bb_put_bytes(b, hdr, hdr_len);
    int zeros = 0;
    for (size_t i = 0; i < rbsp_len; i++) {
        uint8_t c = rbsp[i];
        if (zeros >= 2 && c <= 3) {
            bb_put_u8(b, 0x03);
            zeros = 0;
        }
        bb_put_u8(b, c);
        if (c == 0) zeros++;
        else zeros = 0;
    }
}

/* ---- MSB-first BitWriter ---- */
typedef struct {
    ByteBuf buf;
    uint8_t cur;
    int bit_pos; /* 0..7 bits filled in cur from MSB */
} BitWriter;

static inline void bw_init(BitWriter *w, size_t cap) {
    bb_init(&w->buf, cap);
    w->cur = 0;
    w->bit_pos = 0;
}

static inline void bw_free(BitWriter *w) {
    bb_free(&w->buf);
    w->cur = 0;
    w->bit_pos = 0;
}

static inline void bw_bit(BitWriter *w, uint32_t v) {
    w->cur = (uint8_t)((w->cur << 1) | (v & 1u));
    w->bit_pos++;
    if (w->bit_pos == 8) {
        bb_put_u8(&w->buf, w->cur);
        w->cur = 0;
        w->bit_pos = 0;
    }
}

static inline void bw_bits(BitWriter *w, int n, uint64_t val) {
    for (int i = n - 1; i >= 0; i--) {
        bw_bit(w, (uint32_t)((val >> i) & 1u));
    }
}

static inline void bw_ue(BitWriter *w, uint32_t v) {
    uint64_t code = (uint64_t)v + 1u;
    int bits = 0;
    uint64_t t = code;
    while (t > 1) { t >>= 1; bits++; }
    if (bits > 0) bw_bits(w, bits, 0);
    bw_bits(w, bits + 1, code);
}

static inline void bw_se(BitWriter *w, int32_t v) {
    uint32_t mapped = (v <= 0) ? (uint32_t)(-2 * (int64_t)v) : (uint32_t)(2 * (int64_t)v - 1);
    bw_ue(w, mapped);
}

/* RBSP trailing bits (H.264 / HEVC) */
static inline void bw_rbsp_trailing(BitWriter *w) {
    bw_bit(w, 1);
    while (w->bit_pos != 0) bw_bit(w, 0);
}

/* Byte align with zeros (AV1) */
static inline void bw_align_zero(BitWriter *w) {
    while (w->bit_pos != 0) bw_bit(w, 0);
}

/* AV1 trailing bits: 1 followed by zeros to byte boundary */
static inline void bw_av1_trailing(BitWriter *w) {
    bw_bit(w, 1);
    while (w->bit_pos != 0) bw_bit(w, 0);
}

/* AV1 signed integer su(n) */
static inline void bw_su(BitWriter *w, int n, int32_t val) {
    uint64_t mask = (1ULL << n) - 1ULL;
    bw_bits(w, n, ((uint64_t)(int64_t)val) & mask);
}

/* AV1 non-symmetric unsigned integer ns(n) where 0 <= v < n */
static inline void bw_ns(BitWriter *w, uint32_t n, uint32_t v) {
    if (n <= 1) return;
    int width = 0;
    uint32_t tmp = n;
    while (tmp > 0) { tmp >>= 1; width++; }
    uint32_t m = (1u << width) - n;
    if (v < m) {
        bw_bits(w, width - 1, v);
    } else {
        uint32_t extra = v + m;
        bw_bits(w, width - 1, extra >> 1);
        bw_bit(w, extra & 1u);
    }
}

/* AV1 floor(log2(x)) for x >= 1 */
static inline int av1_floor_log2(uint32_t x) {
    int s = 0;
    while (x > 1) { x >>= 1; s++; }
    return s;
}

/* AV1 tile_log2(blkSize, target) */
static inline int av1_tile_log2(int blk_size, int target) {
    int k = 0;
    for (k = 0; (blk_size << k) < target; k++) {}
    return k;
}

/* AV1 unsigned little-endian bytes inside byte-aligned buffer */
static inline void bw_put_bytes_aligned(BitWriter *w, const uint8_t *src, size_t n) {
    bw_align_zero(w);
    bb_put_bytes(&w->buf, src, n);
}

/* ---- MSB-first RBSP BitReader (for parsing H.264/HEVC slice headers) ---- */
typedef struct {
    const uint8_t *data;
    size_t size;
    size_t bit_pos;
    bool error;
} BitReader;

static inline void br_init(BitReader *r, const uint8_t *data, size_t size) {
    r->data = data;
    r->size = size;
    r->bit_pos = 0;
    r->error = false;
}

static inline uint32_t br_bit(BitReader *r) {
    if (r->bit_pos >= r->size * 8) {
        r->error = true;
        return 0;
    }
    uint32_t v = (r->data[r->bit_pos >> 3] >> (7 - (r->bit_pos & 7))) & 1u;
    r->bit_pos++;
    return v;
}

static inline uint32_t br_bits(BitReader *r, int n) {
    uint32_t v = 0;
    for (int i = 0; i < n; i++) v = (v << 1) | br_bit(r);
    return v;
}

static inline uint32_t br_ue(BitReader *r) {
    int zeros = 0;
    while (!r->error && zeros < 32 && br_bit(r) == 0) zeros++;
    if (zeros == 0) return 0;
    uint32_t rest = br_bits(r, zeros);
    return ((1u << zeros) - 1u) + rest;
}

static inline int32_t br_se(BitReader *r) {
    uint32_t code = br_ue(r);
    if (code & 1u) return (int32_t)((code + 1u) >> 1);
    return -(int32_t)(code >> 1);
}

/* Remove 0x00 0x00 0x03 emulation prevention bytes from NAL payload into dst */
static inline size_t nal_to_rbsp(const uint8_t *src, size_t src_len, uint8_t *dst, size_t dst_cap) {
    size_t o = 0;
    int zeros = 0;
    for (size_t i = 0; i < src_len && o < dst_cap; i++) {
        uint8_t c = src[i];
        if (zeros >= 2 && c == 0x03) {
            zeros = 0;
            continue;
        }
        dst[o++] = c;
        if (c == 0) zeros++;
        else zeros = 0;
    }
    return o;
}

/* Skip optional Annex-B start code (00 00 01 or 00 00 00 01) */
static inline const uint8_t *skip_start_code(const uint8_t *p, size_t *len) {
    if (*len >= 4 && p[0] == 0 && p[1] == 0 && p[2] == 0 && p[3] == 1) {
        *len -= 4;
        return p + 4;
    }
    if (*len >= 3 && p[0] == 0 && p[1] == 0 && p[2] == 1) {
        *len -= 3;
        return p + 3;
    }
    return p;
}

#endif /* SHENG_BITSTREAM_H */
