#include "kops_internal.h"

#include <stdio.h>
#if defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
#define KOPS_HAVE_NEON64 1
#endif
#ifndef _WIN32
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#endif

static const char kops_b64_table[65] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

#ifdef KOPS_HAVE_NEON64
static bool kops_b64_force_scalar(void)
{
    static int cached = -1;
    if (cached < 0) {
        const char *env = getenv("KOPS_SCALAR_B64");
        cached = (env && env[0] == '1') ? 1 : 0;
    }
    return cached == 1;
}
#endif

size_t kops_base64_encoded_len(size_t raw_len)
{
    return ((raw_len + 2u) / 3u) * 4u;
}

static bool kops_par_b64_enabled(void)
{
    static int cached = -1;
    if (cached < 0) {
        const char *env = getenv("KOPS_PAR_B64");
        cached = (env && env[0] == '0') ? 0 : 1;
    }
    return cached != 0;
}

static size_t kops_base64_encode_core(const uint8_t *src, size_t len, char *dst)
{
    size_t i = 0, o = 0;
#ifdef KOPS_HAVE_NEON64
    if (len >= 48u && !kops_b64_force_scalar()) {
        uint8x16x4_t tbl;
        const uint8x16_t mask63 = vdupq_n_u8(63u);
        tbl.val[0] = vld1q_u8((const uint8_t *)(kops_b64_table + 0));
        tbl.val[1] = vld1q_u8((const uint8_t *)(kops_b64_table + 16));
        tbl.val[2] = vld1q_u8((const uint8_t *)(kops_b64_table + 32));
        tbl.val[3] = vld1q_u8((const uint8_t *)(kops_b64_table + 48));
        while (i + 48u <= len) {
            const uint8x16x3_t in = vld3q_u8(src + i);
            const uint8x16_t b0 = in.val[0];
            const uint8x16_t b1 = in.val[1];
            const uint8x16_t b2 = in.val[2];
            const uint8x16_t idx0 = vshrq_n_u8(b0, 2);
            const uint8x16_t idx1 = vandq_u8(vorrq_u8(vshlq_n_u8(b0, 4), vshrq_n_u8(b1, 4)), mask63);
            const uint8x16_t idx2 = vandq_u8(vorrq_u8(vshlq_n_u8(b1, 2), vshrq_n_u8(b2, 6)), mask63);
            const uint8x16_t idx3 = vandq_u8(b2, mask63);
            uint8x16x4_t out;
            out.val[0] = vqtbl4q_u8(tbl, idx0);
            out.val[1] = vqtbl4q_u8(tbl, idx1);
            out.val[2] = vqtbl4q_u8(tbl, idx2);
            out.val[3] = vqtbl4q_u8(tbl, idx3);
            vst4q_u8((uint8_t *)(dst + o), out);
            i += 48u;
            o += 64u;
        }
    }
#endif
    while (i + 3u <= len) {
        const uint32_t v = ((uint32_t)src[i] << 16) | ((uint32_t)src[i + 1] << 8) | (uint32_t)src[i + 2];
        dst[o + 0] = kops_b64_table[(v >> 18) & 63u];
        dst[o + 1] = kops_b64_table[(v >> 12) & 63u];
        dst[o + 2] = kops_b64_table[(v >> 6) & 63u];
        dst[o + 3] = kops_b64_table[v & 63u];
        i += 3u;
        o += 4u;
    }
    if (i < len) {
        const uint32_t b0 = src[i];
        const uint32_t b1 = (i + 1u < len) ? src[i + 1] : 0u;
        const uint32_t v = (b0 << 16) | (b1 << 8);
        dst[o + 0] = kops_b64_table[(v >> 18) & 63u];
        dst[o + 1] = kops_b64_table[(v >> 12) & 63u];
        dst[o + 2] = (i + 1u < len) ? kops_b64_table[(v >> 6) & 63u] : '=';
        dst[o + 3] = '=';
        o += 4u;
    }
    return o;
}

typedef struct kops_par_b64_ctx {
    const uint8_t *src;
    char *dst;
    size_t len;
    size_t chunk_raw;
    size_t n_slices;
} kops_par_b64_ctx;

static void kops_par_b64_worker(void *arg, size_t idx)
{
    const kops_par_b64_ctx *c = (const kops_par_b64_ctx *)arg;
    const size_t s0 = idx * c->chunk_raw;
    size_t s1;
    if (s0 >= c->len) {
        return;
    }
    s1 = (idx + 1u == c->n_slices) ? c->len : (s0 + c->chunk_raw);
    if (s1 > c->len) {
        s1 = c->len;
    }
    kops_base64_encode_core(c->src + s0, s1 - s0, c->dst + (s0 / 3u) * 4u);
}

size_t kops_base64_encode_serial(const uint8_t *src, size_t len, char *dst, size_t dst_cap)
{
    const size_t need = kops_base64_encoded_len(len);
    size_t o;
    if (!dst || dst_cap < need) {
        return 0;
    }
    if (!src || len == 0) {
        if (dst_cap > 0) { dst[0] = '\0'; }
        return 0;
    }
    o = kops_base64_encode_core(src, len, dst);
    if (o < dst_cap) {
        dst[o] = '\0';
    }
    return o;
}

size_t kops_base64_encode(const uint8_t *src, size_t len, char *dst, size_t dst_cap)
{
    const size_t need = kops_base64_encoded_len(len);
    size_t o;
    if (!dst || dst_cap < need) {
        return 0;
    }
    if (!src || len == 0) {
        if (dst_cap > 0) { dst[0] = '\0'; }
        return 0;
    }
    if (kops_par_b64_enabled() && len >= (size_t)448 * 1024u) {
        kops_par_b64_ctx ctx;
        const size_t n_slices = (len >= (size_t)1024 * 1024u) ? 6u : 4u;
        size_t chunk_raw = ((len / n_slices) / 48u) * 48u;
        if (chunk_raw < 48u) {
            chunk_raw = ((len / n_slices) / 3u) * 3u;
        }
        if (chunk_raw > 0) {
            ctx.src = src;
            ctx.dst = dst;
            ctx.len = len;
            ctx.chunk_raw = chunk_raw;
            ctx.n_slices = n_slices;
            kops_parallel_for(n_slices, kops_par_b64_worker, &ctx);
            if (need < dst_cap) {
                dst[need] = '\0';
            }
            return need;
        }
    }
    o = kops_base64_encode_core(src, len, dst);
    if (o < dst_cap) {
        dst[o] = '\0';
    }
    return o;
}

bool kops_append_apc_chunked(kops_encoder *enc,
                             const char *first_hdr,
                             const char *cont_hdr,
                             const uint8_t *body, size_t body_len,
                             size_t chunk_bytes)
{
    const size_t total_b64 = kops_base64_encoded_len(body_len);
    size_t max_chunk = chunk_bytes >= 64u ? (chunk_bytes & ~(size_t)3u) : 4096u;
    size_t raw_off = 0;
    size_t chunk_idx = 0;

    if (total_b64 <= max_chunk) {
        /* Single chunk: omit m=0 (Rex compatibility) */
        const size_t hlen = strlen(first_hdr);
        const size_t need = hlen + total_b64 + 3u;
        char *dst = kops_ensure_out_buf(enc, enc->out_len + need);
        size_t n;
        if (!dst) { return false; }
        dst += enc->out_len;
        memcpy(dst, first_hdr, hlen);
        dst[hlen] = ';';
        n = kops_base64_encode(body, body_len, dst + hlen + 1u, total_b64 + 1u);
        if (body_len > 0 && n == 0) { return false; }
        dst[hlen + 1u + n] = '\x1b';
        dst[hlen + 2u + n] = '\\';
        enc->out_len += hlen + 3u + n;
        return true;
    }

    /* Multi-chunk: encode directly from raw slices into out_buf (zero extra b64 temp buffer) */
    {
        const size_t raw_per_chunk = (max_chunk / 4u) * 3u;
        while (raw_off < body_len) {
            const size_t take = (body_len - raw_off > raw_per_chunk) ? raw_per_chunk : (body_len - raw_off);
            const bool more = (raw_off + take < body_len);
            const char *hdr = (chunk_idx == 0) ? first_hdr : cont_hdr;
            const size_t hlen = strlen(hdr);
            const size_t b64_n = kops_base64_encoded_len(take);
            const size_t need = hlen + 5u + b64_n + 2u; /* ",m=X;" + b64 + ST */
            char *dst = kops_ensure_out_buf(enc, enc->out_len + need);
            size_t pos = 0;
            size_t enc_n;
            if (!dst) { return false; }
            dst += enc->out_len;
            memcpy(dst + pos, hdr, hlen);
            pos += hlen;
            dst[pos++] = ',';
            dst[pos++] = 'm';
            dst[pos++] = '=';
            dst[pos++] = more ? '1' : '0';
            dst[pos++] = ';';
            enc_n = kops_base64_encode(body + raw_off, take, dst + pos, b64_n + 1u);
            if (enc_n == 0) { return false; }
            pos += enc_n;
            dst[pos++] = '\x1b';
            dst[pos++] = '\\';
            enc->out_len += pos;
            raw_off += take;
            chunk_idx++;
        }
    }
    return true;
}

bool kops_append_rect_edit(kops_encoder *enc,
                           uint32_t image_id, uint32_t frame_num,
                           const uint8_t *fb, int32_t fb_w, int32_t fb_h, int32_t bpp,
                           const kops_rect *rect, bool use_zlib, size_t chunk_bytes,
                           size_t *out_raw_bytes, size_t *out_comp_bytes,
                           uint64_t *out_comp_ns, uint64_t *out_enc_ns)
{
    const int kitty_f = (bpp == 4) ? 32 : 24;
    const size_t raw_len = (size_t)rect->w * (size_t)rect->h * (size_t)bpp;
    const uint8_t *body = NULL;
    size_t body_len = 0;
    char first_hdr[160];
    char cont_hdr[48];
    uint64_t t0, t1;

    if (raw_len == 0) {
        return true;
    }
    if (out_raw_bytes) { *out_raw_bytes += raw_len; }

    t0 = kops_now_ns();
    if (use_zlib) {
        if (!kops_compress_rect_strided(enc, fb, fb_w, fb_h, bpp, rect, &body, &body_len)) {
            return false;
        }
    } else {
        uint8_t *pbuf = kops_ensure_pack_buf(enc, raw_len);
        if (!pbuf || !kops_pack_rect(fb, fb_w, fb_h, bpp, rect, pbuf, raw_len, &body_len)) {
            return false;
        }
        body = pbuf;
    }
    t1 = kops_now_ns();
    if (out_comp_ns) { *out_comp_ns += (t1 - t0); }
    if (out_comp_bytes) { *out_comp_bytes += body_len; }

    snprintf(first_hdr, sizeof(first_hdr),
             "\x1b_Ga=f,i=%u,r=%u,x=%d,y=%d,f=%d,s=%d,v=%d,t=d,%sX=1,q=2",
             (unsigned)image_id, (unsigned)frame_num,
             (int)rect->x, (int)rect->y, kitty_f, (int)rect->w, (int)rect->h,
             use_zlib ? "o=z," : "");
    snprintf(cont_hdr, sizeof(cont_hdr), "\x1b_Ga=f,q=2");

    t0 = kops_now_ns();
    if (!kops_append_apc_chunked(enc, first_hdr, cont_hdr, body, body_len, chunk_bytes)) {
        return false;
    }
    if (out_enc_ns) { *out_enc_ns += (kops_now_ns() - t0); }
    return true;
}

static bool kops_compose_force_verbose(void)
{
    static int cached = -1;
    if (cached < 0) {
        const char *env = getenv("KOPS_VERBOSE_COMPOSE");
        cached = (env && env[0] == '1') ? 1 : 0;
    }
    return cached == 1;
}

static inline char *kops_put_u32(char *p, uint32_t v)
{
    char tmp[12];
    int n = 0;
    if (v == 0u) {
        *p++ = '0';
        return p;
    }
    while (v > 0u) {
        tmp[n++] = (char)('0' + (v % 10u));
        v /= 10u;
    }
    while (n > 0) {
        *p++ = tmp[--n];
    }
    return p;
}

size_t kops_format_compose_apc(char *dst, size_t dst_cap,
                               uint32_t image_id, uint32_t src_frame, uint32_t dst_frame,
                               int32_t src_x, int32_t src_y,
                               int32_t dst_x, int32_t dst_y,
                               int32_t w, int32_t h)
{
    if (!dst || dst_cap == 0 || image_id == 0 || src_frame == 0 || dst_frame == 0 || w <= 0 || h <= 0) {
        return 0;
    }
    /* Verified against both Kitty graphics.c & Ghostty graphics_command.zig:
     * r=src_frame, c=dst_frame, x/y=dst coords, X/Y=src coords, C=1 overwrite;
     * x, y, X, Y default to 0 when omitted. */
    if (!kops_compose_force_verbose() && dst_cap >= 96u &&
        src_x >= 0 && src_y >= 0 && dst_x >= 0 && dst_y >= 0) {
        char *p = dst;
        memcpy(p, "\x1b_Ga=c,i=", 9u); p += 9u;
        p = kops_put_u32(p, image_id);
        memcpy(p, ",r=", 3u); p += 3u; p = kops_put_u32(p, src_frame);
        memcpy(p, ",c=", 3u); p += 3u; p = kops_put_u32(p, dst_frame);
        memcpy(p, ",w=", 3u); p += 3u; p = kops_put_u32(p, (uint32_t)w);
        memcpy(p, ",h=", 3u); p += 3u; p = kops_put_u32(p, (uint32_t)h);
        if (dst_x != 0) { memcpy(p, ",x=", 3u); p += 3u; p = kops_put_u32(p, (uint32_t)dst_x); }
        if (dst_y != 0) { memcpy(p, ",y=", 3u); p += 3u; p = kops_put_u32(p, (uint32_t)dst_y); }
        if (src_x != 0) { memcpy(p, ",X=", 3u); p += 3u; p = kops_put_u32(p, (uint32_t)src_x); }
        if (src_y != 0) { memcpy(p, ",Y=", 3u); p += 3u; p = kops_put_u32(p, (uint32_t)src_y); }
        memcpy(p, ",C=1,q=2\x1b\\", 10u); p += 10u;
        *p = '\0';
        return (size_t)(p - dst);
    }
    {
        const int n = snprintf(dst, dst_cap,
                               "\x1b_Ga=c,i=%u,r=%u,c=%u,w=%d,h=%d,x=%d,y=%d,X=%d,Y=%d,C=1,q=2\x1b\\",
                               (unsigned)image_id, (unsigned)src_frame, (unsigned)dst_frame,
                               (int)w, (int)h, (int)dst_x, (int)dst_y, (int)src_x, (int)src_y);
        return (n > 0 && (size_t)n < dst_cap) ? (size_t)n : 0u;
    }
}

size_t kops_format_animate_select_apc(char *dst, size_t dst_cap,
                                      uint32_t image_id, uint32_t frame_num)
{
    int n;
    if (!dst || dst_cap == 0 || image_id == 0 || frame_num == 0) {
        return 0;
    }
    n = snprintf(dst, dst_cap, "\x1b_Ga=a,i=%u,c=%u,s=1,q=2\x1b\\",
                 (unsigned)image_id, (unsigned)frame_num);
    return (n > 0 && (size_t)n < dst_cap) ? (size_t)n : 0u;
}

size_t kops_format_place_virtual_apc(char *dst, size_t dst_cap,
                                     uint32_t image_id, uint32_t placement_id,
                                     int32_t cols, int32_t rows)
{
    int n;
    if (!dst || dst_cap == 0 || image_id == 0 || cols <= 0 || rows <= 0) {
        return 0;
    }
    n = snprintf(dst, dst_cap, "\x1b_Ga=p,U=1,i=%u,p=%u,c=%d,r=%d,q=2\x1b\\",
                 (unsigned)image_id, (unsigned)(placement_id ? placement_id : 1u),
                 (int)cols, (int)rows);
    return (n > 0 && (size_t)n < dst_cap) ? (size_t)n : 0u;
}

size_t kops_format_place_crop_apc(char *dst, size_t dst_cap,
                                  uint32_t image_id, uint32_t placement_id,
                                  int32_t cell_col, int32_t cell_row,
                                  int32_t src_x, int32_t src_y,
                                  int32_t src_w, int32_t src_h,
                                  int32_t off_x, int32_t off_y,
                                  int32_t z_index)
{
    size_t pos = 0;
    int n;
    if (!dst || dst_cap < 48u || image_id == 0) {
        return 0;
    }
    if (cell_col >= 1 && cell_row >= 1) {
        n = snprintf(dst + pos, dst_cap - pos, "\x1b[%d;%dH", (int)cell_row, (int)cell_col);
        if (n <= 0 || pos + (size_t)n >= dst_cap) { return 0; }
        pos += (size_t)n;
    }
    n = snprintf(dst + pos, dst_cap - pos, "\x1b_Ga=p,i=%u,p=%u,C=1",
                 (unsigned)image_id, (unsigned)(placement_id ? placement_id : 1u));
    if (n <= 0 || pos + (size_t)n >= dst_cap) { return 0; }
    pos += (size_t)n;
    if (src_x > 0) {
        n = snprintf(dst + pos, dst_cap - pos, ",x=%d", (int)src_x);
        if (n <= 0 || pos + (size_t)n >= dst_cap) { return 0; }
        pos += (size_t)n;
    }
    if (src_y > 0) {
        n = snprintf(dst + pos, dst_cap - pos, ",y=%d", (int)src_y);
        if (n <= 0 || pos + (size_t)n >= dst_cap) { return 0; }
        pos += (size_t)n;
    }
    if (src_w > 0) {
        n = snprintf(dst + pos, dst_cap - pos, ",w=%d", (int)src_w);
        if (n <= 0 || pos + (size_t)n >= dst_cap) { return 0; }
        pos += (size_t)n;
    }
    if (src_h > 0) {
        n = snprintf(dst + pos, dst_cap - pos, ",h=%d", (int)src_h);
        if (n <= 0 || pos + (size_t)n >= dst_cap) { return 0; }
        pos += (size_t)n;
    }
    if (off_x > 0) {
        n = snprintf(dst + pos, dst_cap - pos, ",X=%d", (int)off_x);
        if (n <= 0 || pos + (size_t)n >= dst_cap) { return 0; }
        pos += (size_t)n;
    }
    if (off_y > 0) {
        n = snprintf(dst + pos, dst_cap - pos, ",Y=%d", (int)off_y);
        if (n <= 0 || pos + (size_t)n >= dst_cap) { return 0; }
        pos += (size_t)n;
    }
    if (z_index != 0) {
        n = snprintf(dst + pos, dst_cap - pos, ",z=%d", (int)z_index);
        if (n <= 0 || pos + (size_t)n >= dst_cap) { return 0; }
        pos += (size_t)n;
    }
    n = snprintf(dst + pos, dst_cap - pos, ",q=2\x1b\\");
    if (n <= 0 || pos + (size_t)n >= dst_cap) { return 0; }
    pos += (size_t)n;
    return pos;
}

size_t kops_format_delete_apc(char *dst, size_t dst_cap, uint32_t image_id)
{
    int n;
    if (!dst || dst_cap == 0 || image_id == 0) {
        return 0;
    }
    n = snprintf(dst, dst_cap, "\x1b_Ga=d,d=I,i=%u,q=2\x1b\\", (unsigned)image_id);
    return (n > 0 && (size_t)n < dst_cap) ? (size_t)n : 0u;
}

size_t kops_format_delete_placement_apc(char *dst, size_t dst_cap,
                                        uint32_t image_id, uint32_t placement_id)
{
    int n;
    if (!dst || dst_cap == 0 || image_id == 0) {
        return 0;
    }
    n = snprintf(dst, dst_cap, "\x1b_Ga=d,d=i,i=%u,p=%u,q=2\x1b\\",
                 (unsigned)image_id, (unsigned)(placement_id ? placement_id : 1u));
    return (n > 0 && (size_t)n < dst_cap) ? (size_t)n : 0u;
}

static bool kops_tmux_force_scalar(void)
{
    static int cached = -1;
    if (cached < 0) {
        const char *env = getenv("KOPS_SCALAR_TMUX");
        cached = (env && env[0] == '1') ? 1 : 0;
    }
    return cached == 1;
}

size_t kops_wrap_tmux_dcs(const char *apc, size_t apc_len, char *dst, size_t dst_cap)
{
    size_t i = 0, o = 0;
    if (!apc || apc_len == 0 || !dst) {
        return 0;
    }
    if (kops_tmux_force_scalar()) {
        size_t esc_count = 0;
        for (i = 0; i < apc_len; ++i) {
            if ((unsigned char)apc[i] == 0x1bu) {
                esc_count++;
            }
        }
        /* "\x1bPtmux;" (7) + apc_len + esc_count + "\x1b\\" (2) */
        if (dst_cap < 9u + apc_len + esc_count) {
            return 0;
        }
        memcpy(dst + o, "\x1bPtmux;", 7u);
        o += 7u;
        for (i = 0; i < apc_len; ++i) {
            if ((unsigned char)apc[i] == 0x1bu) {
                dst[o++] = '\x1b';
            }
            dst[o++] = apc[i];
        }
        dst[o++] = '\x1b';
        dst[o++] = '\\';
        if (o < dst_cap) {
            dst[o] = '\0';
        }
        return o;
    }

    /* Minimum output is 7 ("\x1bPtmux;") + apc_len + 2 ("\x1b\\"). */
    if (dst_cap < 9u + apc_len) {
        return 0;
    }
    {
        const size_t limit = dst_cap - 2u;
        const uint8_t *src = (const uint8_t *)apc;
        uint8_t *out = (uint8_t *)dst;
        memcpy(out, "\x1bPtmux;", 7u);
        o = 7u;

#ifdef KOPS_HAVE_NEON64
        {
            const uint8x16_t v_esc = vdupq_n_u8(0x1bu);
            while (i + 32u <= apc_len) {
                const uint8x16_t v0 = vld1q_u8(src + i);
                const uint8x16_t v1 = vld1q_u8(src + i + 16u);
                const uint8x16_t eq = vorrq_u8(vceqq_u8(v0, v_esc), vceqq_u8(v1, v_esc));
                if (vmaxvq_u32(vreinterpretq_u32_u8(eq)) == 0u) {
                    if (o + 32u > limit) {
                        return 0;
                    }
                    vst1q_u8(out + o, v0);
                    vst1q_u8(out + o + 16u, v1);
                    i += 32u;
                    o += 32u;
                } else {
                    const size_t chunk_end = i + 32u;
                    for (; i < chunk_end; ++i) {
                        const uint8_t c = src[i];
                        if (c == 0x1bu) {
                            if (o + 2u > limit) {
                                return 0;
                            }
                            out[o++] = 0x1bu;
                            out[o++] = 0x1bu;
                        } else {
                            if (o + 1u > limit) {
                                return 0;
                            }
                            out[o++] = c;
                        }
                    }
                }
            }
        }
#else
        while (i < apc_len) {
            const uint8_t *esc = (const uint8_t *)memchr(src + i, 0x1bu, apc_len - i);
            if (!esc) {
                const size_t run = apc_len - i;
                if (o + run > limit) {
                    return 0;
                }
                memcpy(out + o, src + i, run);
                o += run;
                i = apc_len;
                break;
            }
            {
                const size_t run = (size_t)(esc - (src + i));
                if (o + run + 2u > limit) {
                    return 0;
                }
                if (run > 0) {
                    memcpy(out + o, src + i, run);
                    o += run;
                }
                out[o++] = 0x1bu;
                out[o++] = 0x1bu;
                i += run + 1u;
            }
        }
#endif
        for (; i < apc_len; ++i) {
            const uint8_t c = src[i];
            if (c == 0x1bu) {
                if (o + 2u > limit) {
                    return 0;
                }
                out[o++] = 0x1bu;
                out[o++] = 0x1bu;
            } else {
                if (o + 1u > limit) {
                    return 0;
                }
                out[o++] = c;
            }
        }
        out[o++] = 0x1bu;
        out[o++] = '\\';
        if (o < dst_cap) {
            out[o] = '\0';
        }
        return o;
    }
}

static size_t kops_format_named_transmit(char *dst, size_t dst_cap,
                                         char medium, uint32_t image_id,
                                         int32_t w, int32_t h, int32_t bpp,
                                         size_t data_size, size_t region_size,
                                         bool place_now, int32_t place_cols, int32_t place_rows,
                                         bool transient, const char *b64_name)
{
    const int kitty_f = (bpp == 4) ? 32 : 24;
    char sz_opt[32];
    const char *n_opt = transient ? ",N=1" : "";
    int n;

    if (region_size > data_size) {
        snprintf(sz_opt, sizeof(sz_opt), ",S=%zu", data_size);
    } else {
        sz_opt[0] = '\0';
    }
    if (place_now && place_cols > 0 && place_rows > 0) {
        n = snprintf(dst, dst_cap,
                     "\x1b_Ga=T,f=%d,t=%c,i=%u,p=1,s=%d,v=%d,c=%d,r=%d,C=1%s%s,q=2;%s\x1b\\",
                     kitty_f, medium, (unsigned)image_id, (int)w, (int)h,
                     (int)place_cols, (int)place_rows, sz_opt, n_opt, b64_name);
    } else if (place_now) {
        n = snprintf(dst, dst_cap,
                     "\x1b_Ga=T,f=%d,t=%c,i=%u,p=1,s=%d,v=%d,C=1%s%s,q=2;%s\x1b\\",
                     kitty_f, medium, (unsigned)image_id, (int)w, (int)h,
                     sz_opt, n_opt, b64_name);
    } else {
        n = snprintf(dst, dst_cap,
                     "\x1b_Ga=t,f=%d,t=%c,i=%u,s=%d,v=%d%s%s,q=2;%s\x1b\\",
                     kitty_f, medium, (unsigned)image_id, (int)w, (int)h,
                     sz_opt, n_opt, b64_name);
    }
    return (n > 0 && (size_t)n < dst_cap) ? (size_t)n : 0u;
}

size_t kops_emit_shm_transmit_ex(kops_shm_pool *pool, char *dst, size_t dst_cap,
                                 uint32_t image_id,
                                 const uint8_t *pixels, int32_t w, int32_t h, int32_t bpp,
                                 bool place_now, int32_t place_cols, int32_t place_rows,
                                 bool transient)
{
#ifdef _WIN32
    (void)pool; (void)dst; (void)dst_cap; (void)image_id; (void)pixels;
    (void)w; (void)h; (void)bpp; (void)place_now; (void)place_cols; (void)place_rows;
    (void)transient;
    return 0;
#else
    const size_t raw_len = (size_t)w * (size_t)h * (size_t)bpp;
    char b64_name[128];
    size_t b64_n, n;

    if (!dst || dst_cap < 128u || !pixels || image_id == 0 ||
        w <= 0 || h <= 0 || (bpp != 3 && bpp != 4)) {
        return 0;
    }

    if (pool) {
        kops_shm_region reg;
        if (!kops_shm_pool_acquire(pool, raw_len, &reg)) {
            return 0;
        }
        memcpy(reg.data, pixels, raw_len);
        b64_n = kops_base64_encode((const uint8_t *)reg.name, strlen(reg.name), b64_name, sizeof(b64_name));
        if (b64_n == 0) {
            kops_shm_region_abort(&reg);
            return 0;
        }
        n = kops_format_named_transmit(dst, dst_cap, 's', image_id, w, h, bpp,
                                       raw_len, reg.len, place_now, place_cols, place_rows,
                                       transient, b64_name);
        if (n == 0) {
            kops_shm_region_abort(&reg);
            return 0;
        }
        kops_shm_region_detach(&reg);
        return n;
    }

    {
        static uint32_t seq = 1u;
        char name[64];
        int fd;
        void *map;

        snprintf(name, sizeof(name), "/kops-%ld-%u", (long)getpid(), (unsigned)(seq++));
        fd = shm_open(name, O_CREAT | O_EXCL | O_RDWR, 0600);
        if (fd < 0) {
            return 0;
        }
        if (ftruncate(fd, (off_t)raw_len) != 0) {
            close(fd);
            shm_unlink(name);
            return 0;
        }
        map = mmap(NULL, raw_len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (map == MAP_FAILED) {
            close(fd);
            shm_unlink(name);
            return 0;
        }
        memcpy(map, pixels, raw_len);
        munmap(map, raw_len);
        close(fd);

        b64_n = kops_base64_encode((const uint8_t *)name, strlen(name), b64_name, sizeof(b64_name));
        if (b64_n == 0) {
            shm_unlink(name);
            return 0;
        }
        n = kops_format_named_transmit(dst, dst_cap, 's', image_id, w, h, bpp,
                                       raw_len, raw_len, place_now, place_cols, place_rows,
                                       transient, b64_name);
        if (n == 0) {
            shm_unlink(name);
            return 0;
        }
        return n;
    }
#endif
}

size_t kops_emit_shm_transmit(char *dst, size_t dst_cap,
                              uint32_t image_id,
                              const uint8_t *pixels, int32_t w, int32_t h, int32_t bpp,
                              bool place_now, int32_t place_cols, int32_t place_rows)
{
    return kops_emit_shm_transmit_ex(NULL, dst, dst_cap, image_id, pixels, w, h, bpp,
                                     place_now, place_cols, place_rows, false);
}

size_t kops_emit_temp_file_transmit(char *dst, size_t dst_cap,
                                    uint32_t image_id,
                                    const uint8_t *pixels, int32_t w, int32_t h, int32_t bpp,
                                    bool place_now, int32_t place_cols, int32_t place_rows,
                                    bool transient)
{
#ifdef _WIN32
    (void)dst; (void)dst_cap; (void)image_id; (void)pixels;
    (void)w; (void)h; (void)bpp; (void)place_now; (void)place_cols; (void)place_rows;
    (void)transient;
    return 0;
#else
    static uint32_t tseq = 1u;
    const size_t raw_len = (size_t)w * (size_t)h * (size_t)bpp;
    const char *tmpdir = getenv("TMPDIR");
    char path[192];
    char b64_path[320];
    int fd;
    size_t written = 0, b64_n, n;

    if (!dst || dst_cap < 160u || !pixels || image_id == 0 ||
        w <= 0 || h <= 0 || (bpp != 3 && bpp != 4)) {
        return 0;
    }
    if (!tmpdir || !tmpdir[0] || strlen(tmpdir) > 96u) {
        tmpdir = "/tmp";
    }
    {
        const size_t tlen = strlen(tmpdir);
        const char *sep = (tlen > 0 && tmpdir[tlen - 1] == '/') ? "" : "/";
        snprintf(path, sizeof(path), "%s%stty-graphics-protocol-kops-%ld-%u.raw",
                 tmpdir, sep, (long)getpid(), (unsigned)(tseq++));
    }
    fd = open(path, O_CREAT | O_EXCL | O_WRONLY, 0600);
    if (fd < 0) {
        return 0;
    }
    while (written < raw_len) {
        const ssize_t wr = write(fd, pixels + written, raw_len - written);
        if (wr <= 0) {
            close(fd);
            unlink(path);
            return 0;
        }
        written += (size_t)wr;
    }
    close(fd);

    b64_n = kops_base64_encode((const uint8_t *)path, strlen(path), b64_path, sizeof(b64_path));
    if (b64_n == 0) {
        unlink(path);
        return 0;
    }
    n = kops_format_named_transmit(dst, dst_cap, 't', image_id, w, h, bpp,
                                   raw_len, raw_len, place_now, place_cols, place_rows,
                                   transient, b64_path);
    if (n == 0) {
        unlink(path);
        return 0;
    }
    return n;
#endif
}
