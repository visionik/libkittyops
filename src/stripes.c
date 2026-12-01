#include "kops_internal.h"

#include <stdio.h>

#define KOPS_STRIPE_DEFAULT_PX 128
#define KOPS_STRIPE_DEFAULT_BASE_ID 1000000u
#define KOPS_STRIPE_DEFAULT_HIDDEN_BUDGET ((size_t)64u * 1024u * 1024u)

typedef struct kops_stripe_entry {
    int64_t stripe_idx;
    uint32_t image_id;
    int32_t height;
    bool dirty;
    bool placed;
    int32_t last_scr_x;
    int32_t last_scr_y;
    int32_t last_src_y;
    int32_t last_src_h;
    uint64_t last_used;
} kops_stripe_entry;

struct kops_stripe_layer {
    kops_stripe_cfg cfg;
    kops_stripe_entry *entries;
    int32_t count;
    int32_t cap;
    uint32_t next_id_off;
    uint64_t clock;
    uint8_t *pixel_buf;
    size_t pixel_cap;
};

static kops_stripe_entry *kops_stripe_find(kops_stripe_layer *layer, int64_t idx)
{
    int32_t i;
    for (i = 0; i < layer->count; ++i) {
        if (layer->entries[i].stripe_idx == idx) {
            return &layer->entries[i];
        }
    }
    return NULL;
}

static uint32_t kops_stripe_alloc_id(kops_stripe_layer *layer)
{
    uint32_t id;
    int32_t tries = 0;
    for (;;) {
        int32_t i;
        bool used = false;
        id = layer->cfg.base_image_id + (layer->next_id_off++ % 500000u);
        for (i = 0; i < layer->count; ++i) {
            if (layer->entries[i].image_id == id) {
                used = true;
                break;
            }
        }
        if (!used || ++tries > 500000) {
            return id;
        }
    }
}

static kops_stripe_entry *kops_stripe_insert(kops_stripe_layer *layer, int64_t idx, int32_t h)
{
    kops_stripe_entry *e;
    if (layer->count == layer->cap) {
        const int32_t new_cap = layer->cap ? layer->cap * 2 : 32;
        kops_stripe_entry *nb = (kops_stripe_entry *)realloc(
            layer->entries, (size_t)new_cap * sizeof(kops_stripe_entry));
        if (!nb) {
            return NULL;
        }
        layer->entries = nb;
        layer->cap = new_cap;
    }
    e = &layer->entries[layer->count++];
    memset(e, 0, sizeof(*e));
    e->stripe_idx = idx;
    e->image_id = kops_stripe_alloc_id(layer);
    e->height = h;
    e->dirty = true;
    e->placed = false;
    e->last_scr_x = -1;
    e->last_scr_y = -1;
    return e;
}

kops_stripe_layer *kops_stripe_layer_create(const kops_stripe_cfg *cfg)
{
    kops_stripe_layer *layer;
    if (!cfg || cfg->viewport.w <= 0 || cfg->viewport.h <= 0 ||
        cfg->cell_w <= 0 || cfg->cell_h <= 0) {
        return NULL;
    }
    layer = (kops_stripe_layer *)calloc(1, sizeof(kops_stripe_layer));
    if (!layer) {
        return NULL;
    }
    layer->cfg = *cfg;
    if (layer->cfg.stripe_px < 16 || layer->cfg.stripe_px > 512) {
        layer->cfg.stripe_px = KOPS_STRIPE_DEFAULT_PX;
    }
    if (layer->cfg.keep_screens < 0) {
        layer->cfg.keep_screens = 0;
    }
    if (layer->cfg.hidden_budget_bytes == 0) {
        layer->cfg.hidden_budget_bytes = KOPS_STRIPE_DEFAULT_HIDDEN_BUDGET;
    }
    if (layer->cfg.base_image_id == 0) {
        layer->cfg.base_image_id = KOPS_STRIPE_DEFAULT_BASE_ID;
    }
    if (layer->cfg.bpp != 3 && layer->cfg.bpp != 4) {
        layer->cfg.bpp = 4;
    }
    return layer;
}

void kops_stripe_layer_destroy(kops_stripe_layer *layer)
{
    if (!layer) {
        return;
    }
    free(layer->entries);
    free(layer->pixel_buf);
    free(layer);
}

void kops_stripe_layer_invalidate_all(kops_stripe_layer *layer)
{
    int32_t i;
    if (!layer) {
        return;
    }
    for (i = 0; i < layer->count; ++i) {
        layer->entries[i].dirty = true;
    }
}

void kops_stripe_layer_invalidate_range(kops_stripe_layer *layer, int64_t doc_y0, int64_t doc_y1)
{
    int32_t i;
    if (!layer || doc_y1 <= doc_y0) {
        return;
    }
    for (i = 0; i < layer->count; ++i) {
        const int64_t sy0 = layer->entries[i].stripe_idx * (int64_t)layer->cfg.stripe_px;
        const int64_t sy1 = sy0 + (int64_t)layer->entries[i].height;
        if (sy1 > doc_y0 && sy0 < doc_y1) {
            layer->entries[i].dirty = true;
        }
    }
}

bool kops_stripe_layer_clear(kops_stripe_layer *layer, kops_encoder *enc,
                             const kops_caps *caps_in,
                             const char **out_apc, size_t *out_len)
{
    kops_caps caps;
    int32_t i;
    if (!layer || !enc) {
        return false;
    }
    if (caps_in) { caps = *caps_in; }
    else { kops_caps_default(&caps); }
    enc->out_len = 0;

    for (i = 0; i < layer->count; ++i) {
        char cmd[64];
        const size_t n = kops_format_delete_apc(cmd, sizeof(cmd), layer->entries[i].image_id);
        if (n > 0 && !kops_out_append(enc, cmd, n)) {
            return false;
        }
    }
    layer->count = 0;
    if (caps.tmux_passthrough && enc->out_len > 0) {
        if (!kops_out_wrap_tmux(enc)) {
            return false;
        }
    }
    if (out_apc) { *out_apc = enc->out_buf ? enc->out_buf : ""; }
    if (out_len) { *out_len = enc->out_len; }
    return true;
}

static bool kops_stripe_upload(kops_encoder *enc, uint32_t image_id,
                               const uint8_t *pixels, int32_t w, int32_t h, int32_t bpp,
                               const kops_caps *caps)
{
    const size_t raw_len = (size_t)w * (size_t)h * (size_t)bpp;
    const int kitty_f = (bpp == 4) ? 32 : 24;
    const size_t chunk = caps->max_escape_bytes >= 64u ? caps->max_escape_bytes : 262144u;

    if (caps->shm) {
        char shm_apc[256];
        size_t n;
        if (!enc->shm_pool && !enc->shm_pool_tried) {
            enc->shm_pool_tried = true;
            enc->shm_pool = kops_shm_pool_create();
        }
        n = kops_emit_shm_transmit_ex(enc->shm_pool, shm_apc, sizeof(shm_apc),
                                      image_id, pixels, w, h, bpp,
                                      false, 0, 0, false);
        if (n > 0) {
            return kops_out_append(enc, shm_apc, n);
        }
    }
    if (caps->temp_file) {
        char tf_apc[512];
        const size_t n = kops_emit_temp_file_transmit(tf_apc, sizeof(tf_apc),
                                                      image_id, pixels, w, h, bpp,
                                                      false, 0, 0, false);
        if (n > 0) {
            return kops_out_append(enc, tf_apc, n);
        }
    }
    {
        const uint8_t *zptr = NULL;
        size_t zlen = 0;
        char first_hdr[160];
        if (!kops_compress_zlib(enc, pixels, raw_len, &zptr, &zlen)) {
            return false;
        }
        snprintf(first_hdr, sizeof(first_hdr),
                 "\x1b_Ga=t,t=d,i=%u,f=%d,s=%d,v=%d,o=z,q=2",
                 (unsigned)image_id, kitty_f, (int)w, (int)h);
        return kops_append_apc_chunked(enc, first_hdr, "\x1b_Gq=2", zptr, zlen, chunk);
    }
}

bool kops_stripe_layer_present(kops_stripe_layer *layer,
                               kops_encoder *enc,
                               int64_t scroll_y, int64_t doc_h,
                               kops_stripe_render_fn render_fn, void *userdata,
                               const kops_caps *caps_in,
                               const char **out_apc, size_t *out_len,
                               kops_stripe_stats *out_stats)
{
    kops_caps caps;
    kops_stripe_stats st;
    const int32_t spx = layer ? layer->cfg.stripe_px : 0;
    const kops_rect vp = layer ? layer->cfg.viewport : (kops_rect){ 0, 0, 0, 0 };
    int64_t vis_top, vis_bot, s_first, s_last, s_idx;
    int64_t keep_margin;
    int32_t i;

    if (!layer || !enc || !render_fn || doc_h <= 0) {
        return false;
    }
    if (caps_in) { caps = *caps_in; }
    else { kops_caps_default(&caps); }
    memset(&st, 0, sizeof(st));
    enc->out_len = 0;
    layer->clock++;

    if (scroll_y < 0) { scroll_y = 0; }
    if (scroll_y >= doc_h) { scroll_y = doc_h - 1; }

    vis_top = scroll_y;
    vis_bot = scroll_y + (int64_t)vp.h;
    if (vis_bot > doc_h) { vis_bot = doc_h; }
    s_first = vis_top / (int64_t)spx;
    s_last = (vis_bot - 1) / (int64_t)spx;

    /* 1. Upload missing/dirty visible stripes & emit cropped/sub-cell a=p placements. */
    {
        const size_t max_stripe_bytes = (size_t)vp.w * (size_t)spx * (size_t)layer->cfg.bpp;
        if (!layer->pixel_buf || layer->pixel_cap < max_stripe_bytes) {
            uint8_t *nb = (uint8_t *)realloc(layer->pixel_buf, max_stripe_bytes);
            if (!nb) { return false; }
            layer->pixel_buf = nb;
            layer->pixel_cap = max_stripe_bytes;
        }

        for (s_idx = s_first; s_idx <= s_last; ++s_idx) {
            const int64_t sy0 = s_idx * (int64_t)spx;
            int64_t sy1 = sy0 + (int64_t)spx;
            int32_t sh;
            int64_t clip_y0, clip_y1;
            int32_t src_y, src_h, scr_x, scr_y, cell_col, cell_row, off_x, off_y;
            kops_stripe_entry *e;
            bool need_place = false;

            if (sy1 > doc_h) { sy1 = doc_h; }
            sh = (int32_t)(sy1 - sy0);
            if (sh <= 0) { continue; }
            st.visible_stripes++;

            e = kops_stripe_find(layer, s_idx);
            if (!e) {
                e = kops_stripe_insert(layer, s_idx, sh);
                if (!e) { return false; }
            } else if (e->height != sh) {
                e->height = sh;
                e->dirty = true;
            }
            e->last_used = layer->clock;

            if (e->dirty) {
                if (caps.deletes_before_replace && e->placed) {
                    char dcmd[64];
                    const size_t dn = kops_format_delete_apc(dcmd, sizeof(dcmd), e->image_id);
                    if (dn > 0 && !kops_out_append(enc, dcmd, dn)) { return false; }
                }
                if (!render_fn(s_idx, sy0, vp.w, sh, layer->pixel_buf, userdata)) {
                    return false;
                }
                if (!kops_stripe_upload(enc, e->image_id, layer->pixel_buf, vp.w, sh,
                                        layer->cfg.bpp, &caps)) {
                    return false;
                }
                e->dirty = false;
                st.uploaded_stripes++;
                st.raw_bytes += (size_t)vp.w * (size_t)sh * (size_t)layer->cfg.bpp;
                need_place = true;
            }

            clip_y0 = (sy0 > vis_top) ? sy0 : vis_top;
            clip_y1 = (sy1 < vis_bot) ? sy1 : vis_bot;
            src_y = (int32_t)(clip_y0 - sy0);
            src_h = (int32_t)(clip_y1 - clip_y0);
            scr_x = vp.x;
            scr_y = vp.y + (int32_t)(clip_y0 - vis_top);

            if (!e->placed || e->last_scr_x != scr_x || e->last_scr_y != scr_y ||
                e->last_src_y != src_y || e->last_src_h != src_h) {
                need_place = true;
            }

            if (need_place) {
                char pcmd[160];
                size_t pn;
                cell_col = (scr_x / layer->cfg.cell_w) + 1;
                off_x = scr_x % layer->cfg.cell_w;
                cell_row = (scr_y / layer->cfg.cell_h) + 1;
                off_y = scr_y % layer->cfg.cell_h;
                pn = kops_format_place_crop_apc(pcmd, sizeof(pcmd), e->image_id, 1u,
                                                cell_col, cell_row,
                                                0, src_y, vp.w, src_h,
                                                off_x, off_y, layer->cfg.z_index);
                if (pn == 0 || !kops_out_append(enc, pcmd, pn)) {
                    return false;
                }
                e->placed = true;
                e->last_scr_x = scr_x;
                e->last_scr_y = scr_y;
                e->last_src_y = src_y;
                e->last_src_h = src_h;
                st.repositioned_stripes++;
            }
        }
    }

    /* 2. Unplace or evict off-screen stripes beyond keep_screens / hidden_budget_bytes. */
    keep_margin = (int64_t)layer->cfg.keep_screens * (int64_t)vp.h;
    {
        size_t hidden_bytes = 0;
        for (i = 0; i < layer->count; ) {
            kops_stripe_entry *e = &layer->entries[i];
            const bool visible = (e->stripe_idx >= s_first && e->stripe_idx <= s_last);
            if (visible) {
                ++i;
                continue;
            }
            {
                const int64_t sy0 = e->stripe_idx * (int64_t)spx;
                const int64_t sy1 = sy0 + (int64_t)e->height;
                const int64_t dist = (sy1 <= vis_top) ? (vis_top - sy1)
                                                      : ((sy0 >= vis_bot) ? (sy0 - vis_bot) : 0);
                const size_t sbytes = (size_t)vp.w * (size_t)e->height * 4u;
                if (layer->cfg.keep_screens == 0 || dist > keep_margin) {
                    char dcmd[64];
                    const size_t dn = kops_format_delete_apc(dcmd, sizeof(dcmd), e->image_id);
                    if (dn > 0 && !kops_out_append(enc, dcmd, dn)) { return false; }
                    layer->entries[i] = layer->entries[--layer->count];
                    st.evicted_stripes++;
                    continue;
                }
                /* Keep image resident in terminal RAM, but remove on-screen placement! */
                if (e->placed) {
                    char dcmd[64];
                    const size_t dn = kops_format_delete_placement_apc(dcmd, sizeof(dcmd), e->image_id, 1u);
                    if (dn > 0 && !kops_out_append(enc, dcmd, dn)) { return false; }
                    e->placed = false;
                }
                hidden_bytes += sbytes;
                ++i;
            }
        }

        /* Enforce hidden_budget_bytes by evicting oldest off-screen stripes (LRU). */
        while (hidden_bytes > layer->cfg.hidden_budget_bytes) {
            int32_t oldest = -1;
            for (i = 0; i < layer->count; ++i) {
                kops_stripe_entry *e = &layer->entries[i];
                if (e->stripe_idx >= s_first && e->stripe_idx <= s_last) {
                    continue;
                }
                if (oldest < 0 || e->last_used < layer->entries[oldest].last_used) {
                    oldest = i;
                }
            }
            if (oldest < 0) {
                break;
            }
            {
                kops_stripe_entry *e = &layer->entries[oldest];
                const size_t sbytes = (size_t)vp.w * (size_t)e->height * 4u;
                char dcmd[64];
                const size_t dn = kops_format_delete_apc(dcmd, sizeof(dcmd), e->image_id);
                if (dn > 0 && !kops_out_append(enc, dcmd, dn)) { return false; }
                hidden_bytes = (hidden_bytes > sbytes) ? (hidden_bytes - sbytes) : 0u;
                layer->entries[oldest] = layer->entries[--layer->count];
                st.evicted_stripes++;
            }
        }
    }

    if (caps.tmux_passthrough && enc->out_len > 0) {
        if (!kops_out_wrap_tmux(enc)) {
            return false;
        }
    }
    st.wire_bytes = enc->out_len;
    if (out_apc) { *out_apc = enc->out_buf ? enc->out_buf : ""; }
    if (out_len) { *out_len = enc->out_len; }
    if (out_stats) { *out_stats = st; }
    return true;
}
