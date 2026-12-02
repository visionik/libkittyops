#include "kops_internal.h"

#include <stdio.h>

void kops_caps_default(kops_caps *caps)
{
    if (!caps) {
        return;
    }
    memset(caps, 0, sizeof(*caps));
    caps->max_escape_bytes = 262144u;
    caps->storage_bytes = 320000000u;
    caps->frame_edit = true;
    caps->frame_edit_zlib = true;
    caps->compose = true;
    caps->shm = false;
    caps->placeholders = false;
    caps->allow_scroll_compose = true;
    caps->af_max_coverage = 0.90f;
    caps->af_max_pixels = (size_t)1920 * 1080u;
    caps->tile_size = 32;
    caps->coalesce_gap = 2;
    caps->coalesce_max_bloat = 65536u;
    caps->zlib_level = 3;
}

kops_encoder *kops_encoder_create(int32_t zlib_level)
{
    kops_encoder *enc = (kops_encoder *)calloc(1, sizeof(kops_encoder));
    int ncpu;
    if (!enc) {
        return NULL;
    }
    enc->zlib_level = (zlib_level >= 1 && zlib_level <= 9) ? zlib_level : 3;
    ncpu = kops_cpu_count();
    enc->max_slices = ncpu >= KOPS_PZ_MAX_SLICES ? KOPS_PZ_MAX_SLICES : (ncpu >= 2 ? ncpu : 1);
    enc->active_frame = 1u;
    return enc;
}

void kops_encoder_reset(kops_encoder *enc)
{
    if (!enc) {
        return;
    }
    enc->tracked_image_id = 0u;
    enc->tracked_w = 0;
    enc->tracked_h = 0;
    enc->active_frame = 1u;
    enc->frame2_created = false;
    enc->scroll_miss_streak = 0;
    enc->n_zpatches = 0;
    enc->next_z = 2;
}

void kops_encoder_destroy(kops_encoder *enc)
{
    int i;
    if (!enc) {
        return;
    }
    for (i = 0; i < KOPS_PZ_MAX_SLICES; ++i) {
        if (enc->slices[i].stream_init) {
            kops_deflateEnd(&enc->slices[i].stream);
        }
        free(enc->slices[i].pack_buf);
        free(enc->slices[i].out_buf);
    }
    if (enc->zstream_init) {
        kops_deflateEnd(&enc->zstream);
    }
#ifdef KOPS_HAVE_LIBDEFLATE
    if (enc->ld) {
        libdeflate_free_compressor(enc->ld);
    }
#endif
    for (i = 0; i < KOPS_MAX_RECTS; ++i) {
        free(enc->mr[i].pack_buf);
        free(enc->mr[i].z_buf);
        free(enc->mr[i].apc_buf);
#ifdef KOPS_HAVE_LIBDEFLATE
        if (enc->mr[i].ld) {
            libdeflate_free_compressor(enc->mr[i].ld);
        }
#endif
        if (enc->mr[i].zs_init) {
            kops_deflateEnd(&enc->mr[i].zs);
        }
    }
    free(enc->z_buf);
    free(enc->pack_buf);
    free(enc->out_buf);
    free(enc->wrap_buf);
    if (enc->shm_pool) {
        kops_shm_pool_destroy(enc->shm_pool);
    }
    free(enc);
}

uint8_t *kops_ensure_z_buf(kops_encoder *enc, size_t need)
{
    uint8_t *p;
    if (enc->z_buf && enc->z_cap >= need) {
        return enc->z_buf;
    }
    p = (uint8_t *)realloc(enc->z_buf, need);
    if (!p) { return NULL; }
    enc->z_buf = p;
    enc->z_cap = need;
    return p;
}

uint8_t *kops_ensure_pack_buf(kops_encoder *enc, size_t need)
{
    uint8_t *p;
    if (enc->pack_buf && enc->pack_cap >= need) {
        return enc->pack_buf;
    }
    p = (uint8_t *)realloc(enc->pack_buf, need);
    if (!p) { return NULL; }
    enc->pack_buf = p;
    enc->pack_cap = need;
    return p;
}

char *kops_ensure_out_buf(kops_encoder *enc, size_t need)
{
    char *p;
    size_t cap;
    if (enc->out_buf && enc->out_cap >= need) {
        return enc->out_buf;
    }
    cap = enc->out_cap ? enc->out_cap : 65536u;
    while (cap < need) {
        cap *= 2u;
    }
    p = (char *)realloc(enc->out_buf, cap);
    if (!p) { return NULL; }
    enc->out_buf = p;
    enc->out_cap = cap;
    return p;
}

bool kops_out_append(kops_encoder *enc, const void *data, size_t len)
{
    char *dst;
    if (len == 0) {
        return true;
    }
    dst = kops_ensure_out_buf(enc, enc->out_len + len + 1u);
    if (!dst) {
        return false;
    }
    memcpy(dst + enc->out_len, data, len);
    enc->out_len += len;
    dst[enc->out_len] = '\0';
    return true;
}

bool kops_out_wrap_tmux(kops_encoder *enc)
{
    size_t pos = 0, out_pos = 0;
    size_t need;
    char *wbuf;
    if (!enc || enc->out_len == 0) {
        return true;
    }
    /* Upper bound: every byte could be 0x1b (2x) plus 9 bytes DCS framing per APC. */
    need = enc->out_len * 2u + 4096u;
    if (!enc->wrap_buf || enc->wrap_cap < need) {
        wbuf = (char *)realloc(enc->wrap_buf, need);
        if (!wbuf) { return false; }
        enc->wrap_buf = wbuf;
        enc->wrap_cap = need;
    }
    wbuf = enc->wrap_buf;

    /* Wrap each Kitty APC (\x1b_G ... \x1b\\) individually for tmux DCS passthrough. */
    while (pos < enc->out_len) {
        size_t end = pos;
        if (pos + 3u <= enc->out_len &&
            enc->out_buf[pos] == '\x1b' && enc->out_buf[pos + 1] == '_' && enc->out_buf[pos + 2] == 'G') {
            end = pos + 3u;
            while (end + 1u < enc->out_len) {
                if (enc->out_buf[end] == '\x1b' && enc->out_buf[end + 1] == '\\') {
                    end += 2u;
                    break;
                }
                end++;
            }
            if (end > pos) {
                const size_t seg_len = end - pos;
                const size_t max_seg = seg_len * 2u + 16u;
                size_t wn;
                if (out_pos + max_seg + 1u > enc->wrap_cap) {
                    const size_t new_cap = (out_pos + max_seg + 1u) * 2u;
                    char *nb = (char *)realloc(enc->wrap_buf, new_cap);
                    if (!nb) { return false; }
                    enc->wrap_buf = nb;
                    enc->wrap_cap = new_cap;
                    wbuf = nb;
                }
                wn = kops_wrap_tmux_dcs(enc->out_buf + pos, seg_len, wbuf + out_pos, enc->wrap_cap - out_pos);
                if (wn == 0) { return false; }
                out_pos += wn;
                pos = end;
                continue;
            }
        }
        /* Pass non-APC bytes straight through (e.g. cursor moves) */
        if (out_pos + 2u > enc->wrap_cap) {
            const size_t new_cap = (out_pos + 256u) * 2u;
            char *nb = (char *)realloc(enc->wrap_buf, new_cap);
            if (!nb) { return false; }
            enc->wrap_buf = nb;
            enc->wrap_cap = new_cap;
            wbuf = nb;
        }
        wbuf[out_pos++] = enc->out_buf[pos++];
    }
    wbuf[out_pos] = '\0';
    {
        /* Swap wrap_buf <-> out_buf (zero copy!) */
        char *tmp_p = enc->out_buf;
        size_t tmp_c = enc->out_cap;
        enc->out_buf = enc->wrap_buf;
        enc->out_cap = enc->wrap_cap;
        enc->out_len = out_pos;
        enc->wrap_buf = tmp_p;
        enc->wrap_cap = tmp_c;
    }
    return true;
}

static bool kops_encode_full_frame(kops_encoder *enc,
                                   uint32_t image_id,
                                   const uint8_t *curr_fb,
                                   int32_t fb_w, int32_t fb_h, int32_t bpp,
                                   const kops_caps *caps,
                                   kops_stats *st)
{
    const size_t raw_len = (size_t)fb_w * (size_t)fb_h * (size_t)bpp;
    const int kitty_f = (bpp == 4) ? 32 : 24;
    const size_t chunk = caps->max_escape_bytes >= 64u ? caps->max_escape_bytes : 262144u;
    const bool replacing = (enc->tracked_image_id == image_id && enc->tracked_w > 0);
    const char *n_opt = caps->transient_images ? ",N=1" : "";

    /* Reset ping-pong and z-patch state since full transmit recreates base image. */
    if (enc->n_zpatches > 0) {
        int32_t zi;
        for (zi = 0; zi < enc->n_zpatches; ++zi) {
            char dcmd[64];
            const size_t dn = kops_format_delete_apc(dcmd, sizeof(dcmd), enc->zpatches[zi].image_id);
            if (dn > 0 && !kops_out_append(enc, dcmd, dn)) {
                return false;
            }
        }
        enc->n_zpatches = 0;
    }
    enc->next_z = 2;
    enc->tracked_image_id = image_id;
    enc->tracked_w = fb_w;
    enc->tracked_h = fb_h;
    enc->active_frame = 1u;
    enc->frame2_created = false;

    st->raw_bytes = raw_len;
    st->rect_count = 1;

    if (caps->deletes_before_replace && replacing) {
        char dcmd[64];
        const size_t dn = kops_format_delete_apc(dcmd, sizeof(dcmd), image_id);
        if (dn > 0 && !kops_out_append(enc, dcmd, dn)) {
            return false;
        }
    }

    if (caps->shm) {
        char shm_apc[256];
        const uint64_t e0 = kops_now_ns();
        size_t n;
        if (!enc->shm_pool && !enc->shm_pool_tried) {
            enc->shm_pool_tried = true;
            enc->shm_pool = kops_shm_pool_create();
        }
        n = kops_emit_shm_transmit_ex(enc->shm_pool, shm_apc, sizeof(shm_apc), image_id,
                                      curr_fb, fb_w, fb_h, bpp,
                                      !caps->placeholders, 0, 0, caps->transient_images);
        if (n > 0) {
            if (!kops_out_append(enc, shm_apc, n)) { return false; }
            st->encode_ns += (kops_now_ns() - e0);
            st->compressed_bytes = raw_len;
            st->wire_bytes = enc->out_len;
            st->mode = KOPS_MODE_FULL_SHM;
            return true;
        }
    }

    if (caps->temp_file) {
        char tf_apc[512];
        const uint64_t e0 = kops_now_ns();
        const size_t n = kops_emit_temp_file_transmit(tf_apc, sizeof(tf_apc), image_id,
                                                      curr_fb, fb_w, fb_h, bpp,
                                                      !caps->placeholders, 0, 0,
                                                      caps->transient_images);
        if (n > 0) {
            if (!kops_out_append(enc, tf_apc, n)) { return false; }
            st->encode_ns += (kops_now_ns() - e0);
            st->compressed_bytes = raw_len;
            st->wire_bytes = enc->out_len;
            st->mode = KOPS_MODE_FULL_SHM;
            return true;
        }
    }

    {
        const uint8_t *zptr = NULL;
        size_t zlen = 0;
        char first_hdr[160];
        const uint64_t c0 = kops_now_ns();
        uint64_t e0;
        if (!kops_compress_zlib(enc, curr_fb, raw_len, &zptr, &zlen)) {
            return false;
        }
        st->compress_ns += (kops_now_ns() - c0);
        st->compressed_bytes = zlen;

        if (caps->placeholders) {
            snprintf(first_hdr, sizeof(first_hdr),
                     "\x1b_Ga=t,t=d,i=%u,f=%d,s=%d,v=%d,o=z%s,q=2",
                     (unsigned)image_id, kitty_f, (int)fb_w, (int)fb_h, n_opt);
        } else {
            snprintf(first_hdr, sizeof(first_hdr),
                     "\x1b_Ga=T,f=%d,t=d,o=z,i=%u,p=1,s=%d,v=%d,C=1%s,q=2",
                     kitty_f, (unsigned)image_id, (int)fb_w, (int)fb_h, n_opt);
        }
        e0 = kops_now_ns();
        if (!kops_append_apc_chunked(enc, first_hdr, "\x1b_Gq=2", zptr, zlen, chunk)) {
            return false;
        }
        st->encode_ns += (kops_now_ns() - e0);
        st->wire_bytes = enc->out_len;
        st->mode = KOPS_MODE_FULL_DIRECT;
        return true;
    }
}

static inline bool kops_rect_contains(const kops_rect *outer, const kops_rect *inner)
{
    return inner->x >= outer->x && inner->y >= outer->y &&
           (inner->x + inner->w) <= (outer->x + outer->w) &&
           (inner->y + inner->h) <= (outer->y + outer->h);
}

static bool kops_encode_z_patches(kops_encoder *enc,
                                  uint32_t base_image_id,
                                  const uint8_t *curr_fb,
                                  int32_t fb_w, int32_t fb_h, int32_t bpp,
                                  const kops_rect *rects, int32_t n_rects,
                                  const kops_caps *caps,
                                  kops_stats *st)
{
    const uint32_t pool_base = base_image_id + 1000u;
    const int kitty_f = (bpp == 4) ? 32 : 24;
    const size_t chunk = caps->max_escape_bytes >= 64u ? caps->max_escape_bytes : 262144u;
    const char *n_opt = caps->transient_images ? ",N=1" : "";
    kops_zpatch_entry next_live[KOPS_ZPATCH_POOL];
    int32_t next_n = enc->n_zpatches;
    uint32_t retire_ids[KOPS_ZPATCH_POOL];
    int32_t n_retire = 0;
    kops_zpatch_entry send_list[KOPS_MAX_RECTS];
    int32_t n_send = 0;
    int32_t z = enc->next_z >= 2 ? enc->next_z : 2;
    size_t resident_bytes = (size_t)fb_w * (size_t)fb_h * 4u;
    int32_t ri, i;

    if (n_rects <= 0 || n_rects > KOPS_MAX_RECTS || caps->cell_w <= 0 || caps->cell_h <= 0) {
        return false;
    }
    if (next_n > 0) {
        memcpy(next_live, enc->zpatches, (size_t)next_n * sizeof(kops_zpatch_entry));
    }

    for (ri = 0; ri < n_rects; ++ri) {
        const kops_rect r = rects[ri];
        uint32_t reuse_id = 0;
        /* Reclaim any live patches completely covered by r */
        for (i = 0; i < next_n; ) {
            if (kops_rect_contains(&r, &next_live[i].rect)) {
                if (reuse_id == 0) {
                    reuse_id = next_live[i].image_id;
                } else if (n_retire < KOPS_ZPATCH_POOL) {
                    retire_ids[n_retire++] = next_live[i].image_id;
                }
                next_live[i] = next_live[--next_n];
                continue;
            }
            ++i;
        }
        if (reuse_id == 0) {
            uint32_t cand;
            for (cand = 0; cand < KOPS_ZPATCH_POOL; ++cand) {
                const uint32_t id = pool_base + cand;
                bool in_use = false;
                for (i = 0; i < next_n; ++i) {
                    if (next_live[i].image_id == id) { in_use = true; break; }
                }
                for (i = 0; !in_use && i < n_send; ++i) {
                    if (send_list[i].image_id == id) { in_use = true; break; }
                }
                if (!in_use) {
                    reuse_id = id;
                    break;
                }
            }
        }
        if (reuse_id == 0 || next_n >= KOPS_ZPATCH_POOL || z >= (1 << 29)) {
            return false; /* Pool or z-space exhausted -> caller flattens cleanly */
        }
        send_list[n_send].image_id = reuse_id;
        send_list[n_send].rect = r;
        send_list[n_send].z = z++;
        next_live[next_n++] = send_list[n_send];
        n_send++;
    }

    for (i = 0; i < next_n; ++i) {
        resident_bytes += (size_t)next_live[i].rect.w * (size_t)next_live[i].rect.h * 4u;
    }
    if (caps->storage_bytes > 0 && resident_bytes > caps->storage_bytes) {
        return false; /* Would exceed terminal storage budget -> caller flattens */
    }

    /* Emit deletes for covered retired patches */
    for (i = 0; i < n_retire; ++i) {
        char dcmd[64];
        const size_t dn = kops_format_delete_apc(dcmd, sizeof(dcmd), retire_ids[i]);
        if (dn > 0 && !kops_out_append(enc, dcmd, dn)) { return false; }
    }

    /* Emit each z-stacked a=T patch at exact cell + sub-cell pixel coords */
    for (i = 0; i < n_send; ++i) {
        const kops_zpatch_entry *p = &send_list[i];
        const int32_t col = (p->rect.x / caps->cell_w) + 1;
        const int32_t row = (p->rect.y / caps->cell_h) + 1;
        const int32_t ox = p->rect.x % caps->cell_w;
        const int32_t oy = p->rect.y % caps->cell_h;
        const size_t raw_len = (size_t)p->rect.w * (size_t)p->rect.h * (size_t)bpp;
        const uint8_t *zptr = NULL;
        size_t zlen = 0;
        char cup[32];
        char hdr[192];
        int cn;
        uint64_t t0;

        if (caps->deletes_before_replace) {
            char dcmd[64];
            const size_t dn = kops_format_delete_apc(dcmd, sizeof(dcmd), p->image_id);
            if (dn > 0 && !kops_out_append(enc, dcmd, dn)) { return false; }
        }
        cn = snprintf(cup, sizeof(cup), "\x1b[%d;%dH", (int)row, (int)col);
        if (cn <= 0 || !kops_out_append(enc, cup, (size_t)cn)) { return false; }

        t0 = kops_now_ns();
        if (!kops_compress_rect_strided(enc, curr_fb, fb_w, fb_h, bpp, &p->rect, &zptr, &zlen)) {
            return false;
        }
        st->compress_ns += (kops_now_ns() - t0);
        st->raw_bytes += raw_len;
        st->compressed_bytes += zlen;

        snprintf(hdr, sizeof(hdr),
                 "\x1b_Ga=T,f=%d,t=d,o=z,i=%u,p=1,s=%d,v=%d,X=%d,Y=%d,z=%d,C=1%s,q=2",
                 kitty_f, (unsigned)p->image_id, (int)p->rect.w, (int)p->rect.h,
                 (int)ox, (int)oy, (int)p->z, n_opt);
        t0 = kops_now_ns();
        if (!kops_append_apc_chunked(enc, hdr, "\x1b_Gq=2", zptr, zlen, chunk)) {
            return false;
        }
        st->encode_ns += (kops_now_ns() - t0);
    }

    memcpy(enc->zpatches, next_live, (size_t)next_n * sizeof(kops_zpatch_entry));
    enc->n_zpatches = next_n;
    enc->next_z = z;
    st->rect_count = n_send;
    st->wire_bytes = enc->out_len;
    st->mode = KOPS_MODE_Z_PATCH;
    return true;
}

bool kops_encode_frame(kops_encoder *enc,
                       uint32_t image_id,
                       const uint8_t *prev_fb,
                       const uint8_t *curr_fb,
                       int32_t fb_w, int32_t fb_h, int32_t bpp,
                       const kops_caps *caps_in,
                       const char **out_apc,
                       size_t *out_len,
                       kops_stats *out_stats)
{
    kops_caps caps;
    kops_stats st;
    kops_rect rects[KOPS_MAX_RECTS];
    kops_rect coal[KOPS_MAX_RECTS];
    kops_rect bbox;
    int32_t n_rects = 0;
    int32_t tile;
    size_t chunk;
    kops_diff_outcome diff;
    uint64_t t0;

    if (!enc || !curr_fb || image_id == 0 || fb_w <= 0 || fb_h <= 0 || (bpp != 3 && bpp != 4)) {
        return false;
    }
    if (caps_in) {
        caps = *caps_in;
    } else {
        kops_caps_default(&caps);
    }
    memset(&st, 0, sizeof(st));
    enc->out_len = 0;
    tile = (caps.tile_size >= 8 && caps.tile_size <= 128) ? caps.tile_size : 32;
    chunk = caps.max_escape_bytes >= 64u ? caps.max_escape_bytes : 262144u;

    /* Reset tracked image state if image_id or geometry changed */
    if (enc->tracked_image_id != image_id || enc->tracked_w != fb_w || enc->tracked_h != fb_h) {
        enc->tracked_image_id = image_id;
        enc->tracked_w = fb_w;
        enc->tracked_h = fb_h;
        enc->active_frame = 1u;
        enc->frame2_created = false;
        enc->scroll_miss_streak = 0;
    }

    /* Full frame required if no previous frame or neither a=f nor z-patch is usable */
    if (!prev_fb || (!caps.frame_edit && !(caps.z_index_patches && caps.cell_w > 0 && caps.cell_h > 0))) {
        if (!kops_encode_full_frame(enc, image_id, curr_fb, fb_w, fb_h, bpp, &caps, &st)) {
            return false;
        }
        goto done;
    }

    /* 1. Tile diff */
    t0 = kops_now_ns();
    diff = kops_tile_diff_rects(prev_fb, curr_fb, fb_w, fb_h, bpp, tile,
                                caps.af_max_coverage > 0.0f ? caps.af_max_coverage : 0.90f,
                                rects, KOPS_MAX_RECTS, &n_rects, &bbox);
    st.diff_ns = kops_now_ns() - t0;

    if (diff == KOPS_DIFF_NONE) {
        st.mode = KOPS_MODE_SKIP;
        goto done;
    }

    /* 2. Scroll detection + a=c compose (2-frame ping-pong when 2 RGBA frames fit,
     *    or single-frame disjoint-strip in-place a=c when only 1 RGBA frame fits). */
    {
        const size_t one_frame_rgba = (size_t)fb_w * (size_t)fb_h * 4u;
        const size_t two_frame_rgba = one_frame_rgba * 2u;
        const float raw_cov = kops_coverage_ratio(fb_w, fb_h, &bbox);
        const bool two_frame_ok = (caps.storage_bytes == 0 || caps.storage_bytes >= two_frame_rgba);
        const bool inplace_ok = !two_frame_ok && (caps.storage_bytes >= one_frame_rgba);
        const bool can_compose =
            caps.frame_edit && caps.compose && caps.allow_scroll_compose &&
            (two_frame_ok || inplace_ok) &&
            raw_cov >= 0.25f;

        if (can_compose) {
            /* Adaptive backoff: after 4 consecutive misses (e.g. webcam/video/3D),
             * probe only every 30th large frame so non-scrolling streams pay ~0 overhead. */
            const bool probe_now = (enc->scroll_miss_streak < 4) ||
                                   ((enc->scroll_miss_streak % 30) == 0);
            int32_t sdx = 0, sdy = 0;
            float sconf = 0.0f;
            bool scrolled = false;
            if (probe_now) {
                const uint64_t sc0 = kops_now_ns();
                scrolled = kops_detect_scroll(prev_fb, curr_fb, fb_w, fb_h, bpp,
                                              &bbox, &sdx, &sdy, &sconf);
                st.scroll_ns = kops_now_ns() - sc0;
            }

            if (scrolled) {
                kops_rect srects[KOPS_MAX_RECTS];
                kops_rect sbbox;
                int32_t sn = 0;
                const int32_t abs_dx = sdx >= 0 ? sdx : -sdx;
                const int32_t abs_dy = sdy >= 0 ? sdy : -sdy;
                const bool use_roi = (raw_cov < 0.85f) &&
                                     (bbox.w > abs_dx) && (bbox.h > abs_dy);
                const kops_rect *sroi = use_roi ? &bbox : NULL;
                const kops_rect full_box = { 0, 0, fb_w, fb_h };
                const kops_rect shift_box = sroi ? *sroi : full_box;
                const int32_t max_strips = (getenv("KOPS_INPLACE_MAX_STRIPS") && atoi(getenv("KOPS_INPLACE_MAX_STRIPS")) > 0)
                                               ? atoi(getenv("KOPS_INPLACE_MAX_STRIPS"))
                                               : 2200;
                const int32_t n_strips = inplace_ok ? kops_inplace_scroll_strip_count(&shift_box, sdx, sdy) : 0;
                const bool inplace_feasible = inplace_ok && n_strips > 0 && n_strips <= max_strips;
                const uint64_t sd0 = kops_now_ns();
                const kops_diff_outcome sdiff = (two_frame_ok || inplace_feasible)
                    ? kops_diff_shifted_rects_roi(prev_fb, curr_fb, fb_w, fb_h, bpp, sroi, sdx, sdy, tile, 0.90f,
                                                  srects, KOPS_MAX_RECTS, &sn, &sbbox)
                    : KOPS_DIFF_FULL;
                st.scroll_ns += (kops_now_ns() - sd0);

                if (sdiff == KOPS_DIFF_RECT && sn > 0) {
                    size_t shifted_px = 0, unshifted_px = 0;
                    int32_t i;
                    for (i = 0; i < sn; ++i) {
                        shifted_px += (size_t)srects[i].w * (size_t)srects[i].h;
                    }
                    for (i = 0; i < n_rects; ++i) {
                        unshifted_px += (size_t)rects[i].w * (size_t)rects[i].h;
                    }
                    {
                        const size_t eff_shifted = two_frame_ok ? shifted_px : (shifted_px + (size_t)n_strips * 240u);
                        /* Use a=c scroll compose only when it cuts effective dirty pixels by >= 40%. */
                        if (eff_shifted * 5u < unshifted_px * 3u) {
                            const uint32_t src_f = enc->active_frame;
                            const uint32_t dst_f = two_frame_ok ? ((src_f == 1u) ? 2u : 1u) : src_f;
                            char cmd[192];
                            size_t clen;
                            const uint64_t e0 = kops_now_ns();

                            if (two_frame_ok) {
                                const int32_t copy_w = shift_box.w - abs_dx;
                                const int32_t copy_h = shift_box.h - abs_dy;
                                const int32_t src_x = shift_box.x + (sdx < 0 ? -sdx : 0);
                                const int32_t src_y = shift_box.y + (sdy < 0 ? -sdy : 0);
                                const int32_t dst_x = shift_box.x + (sdx > 0 ? sdx : 0);
                                const int32_t dst_y = shift_box.y + (sdy > 0 ? sdy : 0);

                                if (!enc->frame2_created) {
                                    int fn = snprintf(cmd, sizeof(cmd),
                                                      "\x1b_Ga=f,i=%u,f=24,s=1,v=1,t=d,q=2;AAAA\x1b\\",
                                                      (unsigned)image_id);
                                    if (fn <= 0 || !kops_out_append(enc, cmd, (size_t)fn)) {
                                        return false;
                                    }
                                    enc->frame2_created = true;
                                }
                                if (sroi) {
                                    clen = kops_format_compose_apc(cmd, sizeof(cmd), image_id,
                                                                   src_f, dst_f, 0, 0, 0, 0, fb_w, fb_h);
                                    if (clen == 0 || !kops_out_append(enc, cmd, clen)) {
                                        return false;
                                    }
                                }
                                clen = kops_format_compose_apc(cmd, sizeof(cmd), image_id,
                                                               src_f, dst_f,
                                                               src_x, src_y, dst_x, dst_y,
                                                               copy_w, copy_h);
                                if (clen == 0 || !kops_out_append(enc, cmd, clen)) {
                                    return false;
                                }
                            } else {
                                const size_t need = (size_t)n_strips * 96u + 64u;
                                char *dst = kops_ensure_out_buf(enc, enc->out_len + need);
                                if (!dst) { return false; }
                                clen = kops_emit_inplace_scroll_apcs(dst + enc->out_len, need,
                                                                     image_id, src_f, &shift_box, sdx, sdy);
                                if (clen == 0) { return false; }
                                enc->out_len += clen;
                                dst[enc->out_len] = '\0';
                            }
                            st.encode_ns += (kops_now_ns() - e0);

                            /* Coalesce shifted dirty rects (single rect under tmux passthrough) */
                            {
                                int32_t cn = sn;
                                const kops_rect *use_r = srects;
                                if (caps.tmux_passthrough && sn > 1) {
                                    coal[0] = sbbox;
                                    use_r = coal;
                                    cn = 1;
                                } else if (sn > 1 && caps.coalesce_gap > 0) {
                                    cn = kops_coalesce_rects(fb_w, fb_h, srects, sn,
                                                             caps.coalesce_gap, caps.coalesce_max_bloat,
                                                             coal, KOPS_MAX_RECTS);
                                    if (cn > 0) { use_r = coal; }
                                    else { cn = sn; }
                                }
                                if (!kops_append_multi_rect_edit(enc, image_id, dst_f,
                                                                 curr_fb, fb_w, fb_h, bpp,
                                                                 use_r, cn, caps.frame_edit_zlib,
                                                                 !caps.tmux_passthrough, chunk,
                                                                 &st.raw_bytes, &st.compressed_bytes,
                                                                 &st.compress_ns, &st.encode_ns)) {
                                    return false;
                                }
                                st.rect_count = cn;
                            }

                            /* Flip displayed frame to dst_f (only for 2-frame ping-pong) */
                            if (two_frame_ok) {
                                const uint64_t f0 = kops_now_ns();
                                clen = kops_format_animate_select_apc(cmd, sizeof(cmd), image_id, dst_f);
                                if (clen == 0 || !kops_out_append(enc, cmd, clen)) {
                                    return false;
                                }
                                st.encode_ns += (kops_now_ns() - f0);
                            }
                            enc->active_frame = dst_f;
                            enc->scroll_miss_streak = 0;
                            st.scroll_dx = sdx;
                            st.scroll_dy = sdy;
                            st.wire_bytes = enc->out_len;
                            st.mode = KOPS_MODE_SCROLL_COMPOSE;
                            goto done;
                        }
                    }
                }
            }
            enc->scroll_miss_streak++;
        }
    }

    /* 3. Standard a=f (single or multi-rect) vs full-frame fallback */
    {
        const kops_rect *use_r = rects;
        int32_t use_n = n_rects;
        size_t total_px = 0;
        int32_t i;
        float cov;

        if (caps.tmux_passthrough && diff == KOPS_DIFF_RECT && n_rects > 1) {
            /* Under tmux DCS passthrough, coalesce to a single a=f edit to avoid relay flicker. */
            coal[0] = bbox;
            use_r = coal;
            use_n = 1;
        } else if (diff == KOPS_DIFF_RECT && n_rects > 1 && caps.coalesce_gap > 0) {
            const int32_t cn = kops_coalesce_rects(fb_w, fb_h, rects, n_rects,
                                                   caps.coalesce_gap, caps.coalesce_max_bloat,
                                                   coal, KOPS_MAX_RECTS);
            if (cn > 0) {
                use_r = coal;
                use_n = cn;
            }
        } else if (diff == KOPS_DIFF_FULL) {
            use_r = &bbox;
            use_n = 1;
        }

        for (i = 0; i < use_n; ++i) {
            total_px += (size_t)use_r[i].w * (size_t)use_r[i].h;
        }
        cov = (float)((double)total_px / ((double)fb_w * (double)fb_h));

        if (cov >= caps.af_max_coverage || (caps.af_max_pixels > 0 && total_px > caps.af_max_pixels)) {
            /* Already-placed full-frame update on hosts with compressed a=f:
             * use zero-copy multi-band parallel libdeflate a=f + parallel NEON Base64. */
            if (caps.frame_edit && caps.frame_edit_zlib &&
                !caps.shm && !caps.temp_file && !caps.tmux_passthrough && !caps.deletes_before_replace) {
                const kops_rect full_box = { 0, 0, fb_w, fb_h };
                if (kops_append_rect_bands(enc, image_id, enc->active_frame,
                                           curr_fb, fb_w, fb_h, bpp,
                                           &full_box, chunk,
                                           &st.raw_bytes, &st.compressed_bytes,
                                           &st.compress_ns, &st.encode_ns)) {
                    st.rect_count = 1;
                    st.wire_bytes = enc->out_len;
                    st.mode = KOPS_MODE_AF_MULTI;
                    goto done;
                }
            }
            if (!kops_encode_full_frame(enc, image_id, curr_fb, fb_w, fb_h, bpp, &caps, &st)) {
                return false;
            }
            goto done;
        }

        if (!caps.frame_edit) {
            if (kops_encode_z_patches(enc, image_id, curr_fb, fb_w, fb_h, bpp,
                                      use_r, use_n, &caps, &st)) {
                goto done;
            }
            /* Pool/budget full -> flatten cleanly to full frame */
            enc->out_len = 0;
            if (!kops_encode_full_frame(enc, image_id, curr_fb, fb_w, fb_h, bpp, &caps, &st)) {
                return false;
            }
            goto done;
        }

        if (!kops_append_multi_rect_edit(enc, image_id, enc->active_frame,
                                         curr_fb, fb_w, fb_h, bpp,
                                         use_r, use_n, caps.frame_edit_zlib,
                                         !caps.tmux_passthrough, chunk,
                                         &st.raw_bytes, &st.compressed_bytes,
                                         &st.compress_ns, &st.encode_ns)) {
            return false;
        }
        st.rect_count = use_n;
        st.wire_bytes = enc->out_len;
        st.mode = (use_n > 1) ? KOPS_MODE_AF_MULTI : KOPS_MODE_AF_SINGLE;
    }

done:
    if (caps.tmux_passthrough && enc->out_len > 0) {
        const uint64_t w0 = kops_now_ns();
        if (!kops_out_wrap_tmux(enc)) {
            return false;
        }
        st.encode_ns += (kops_now_ns() - w0);
        st.wire_bytes = enc->out_len;
    }
    if (out_apc) { *out_apc = enc->out_buf ? enc->out_buf : ""; }
    if (out_len) { *out_len = enc->out_len; }
    if (out_stats) { *out_stats = st; }
    return true;
}
