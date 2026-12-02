#include "kittyops.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

static int failures = 0;

static void check(bool cond, const char *msg)
{
    if (!cond) {
        fprintf(stderr, "FAIL: %s\n", msg);
        failures++;
    }
}

static void check_int(int64_t got, int64_t want, const char *msg)
{
    if (got != want) {
        fprintf(stderr, "FAIL: %s (got %lld want %lld)\n", msg, (long long)got, (long long)want);
        failures++;
    }
}

static void fill_pattern(uint8_t *fb, int32_t w, int32_t h, int32_t bpp, int32_t scroll_x, int32_t scroll_y)
{
    int32_t y, x;
    for (y = 0; y < h; ++y) {
        const uint32_t sy = (uint32_t)(y - scroll_y);
        const uint32_t by = sy / 4u;
        for (x = 0; x < w; ++x) {
            const uint32_t sx = (uint32_t)(x - scroll_x);
            const uint32_t bx = sx / 4u;
            uint8_t *p = fb + ((size_t)y * (size_t)w + (size_t)x) * (size_t)bpp;
            p[0] = (uint8_t)((bx * 7u + sy * 13u + ((by / 5u) * 53u)) & 0xFFu);
            p[1] = (uint8_t)((bx * 11u ^ (by * 29u)) & 0xFFu);
            p[2] = (uint8_t)(((sx / 9u) * 37u + by * 5u) & 0xFFu);
            if (bpp == 4) {
                p[3] = 255u;
            }
        }
    }
}

static void draw_box(uint8_t *fb, int32_t w, int32_t h, int32_t bpp,
                     int32_t bx, int32_t by, int32_t bw, int32_t bh,
                     uint8_t r, uint8_t g, uint8_t b)
{
    int32_t y, x;
    for (y = by; y < by + bh && y < h; ++y) {
        if (y < 0) { continue; }
        for (x = bx; x < bx + bw && x < w; ++x) {
            if (x < 0) { continue; }
            uint8_t *p = fb + ((size_t)y * (size_t)w + (size_t)x) * (size_t)bpp;
            p[0] = r; p[1] = g; p[2] = b;
            if (bpp == 4) { p[3] = 255u; }
        }
    }
}

static void test_rect_and_coalesce(void)
{
    kops_rect in[2] = { { 10, 10, 20, 20 }, { 31, 10, 20, 20 } };
    kops_rect out[4];
    int32_t n = kops_coalesce_rects(200, 200, in, 2, 2, 0, out, 4);
    check_int(n, 1, "near rects merge with gap=2");
    check_int(out[0].w, 41, "merged width");

    /* Bloat guard: 4:3 game box + overhanging HUD card touching within gap=2 */
    {
        kops_rect game_and_hud[2] = {
            { 240, 0, 1440, 1080 },
            { 1480, 12, 434, 148 }
        };
        /* Merging adds ~234*932 = ~218K clean pixels (> 65536), so bloat guard rejects merge */
        n = kops_coalesce_rects(1920, 1080, game_and_hud, 2, 2, 65536u, out, 4);
        check_int(n, 2, "bloat guard keeps game + HUD separate");
    }
}

static void test_tile_diff_and_xrgb(void)
{
    const int32_t w = 256, h = 128;
    uint8_t *a = (uint8_t *)calloc((size_t)w * (size_t)h * 3u, 1);
    uint8_t *b = (uint8_t *)calloc((size_t)w * (size_t)h * 3u, 1);
    kops_rect rects[16], bbox;
    int32_t count = 0;
    kops_diff_outcome res;

    res = kops_tile_diff_rects(a, b, w, h, 3, 32, 0.90f, rects, 16, &count, &bbox);
    check_int((int)res, (int)KOPS_DIFF_NONE, "identical RGB -> NONE");

    draw_box(b, w, h, 3, 10, 12, 8, 6, 200, 50, 10);
    draw_box(b, w, h, 3, 200, 90, 12, 10, 10, 220, 80);
    res = kops_tile_diff_rects(a, b, w, h, 3, 32, 0.90f, rects, 16, &count, &bbox);
    check_int((int)res, (int)KOPS_DIFF_RECT, "two boxes -> RECT");
    check_int(count, 2, "two boxes -> 2 rects");
    check_int(rects[0].x, 10, "box0 trimmed x");
    check_int(rects[0].y, 12, "box0 trimmed y");
    check_int(rects[0].w, 8, "box0 trimmed w");
    check_int(rects[0].h, 6, "box0 trimmed h");

    /* Fused XRGB8888 -> RGB24 convert + diff */
    {
        uint8_t *xrgb = (uint8_t *)calloc((size_t)w * (size_t)h * 4u, 1);
        uint8_t *scratch = (uint8_t *)calloc((size_t)w * (size_t)h * 3u, 1);
        /* Set pixel (40, 20) to R=0xAA, G=0xBB, B=0xCC in little-endian XRGB8888 (B,G,R,X) */
        const size_t off = ((size_t)20 * (size_t)w + 40u) * 4u;
        xrgb[off + 0] = 0xCCu;
        xrgb[off + 1] = 0xBBu;
        xrgb[off + 2] = 0xAAu;
        xrgb[off + 3] = 0xFFu;
        res = kops_convert_xrgb_and_diff(xrgb, w * 4, scratch, w, h, false, 32, 0.90f,
                                         rects, 16, &count, &bbox);
        check_int((int)res, (int)KOPS_DIFF_RECT, "xrgb single pixel -> RECT");
        check_int(count, 1, "xrgb single pixel count");
        check_int(rects[0].x, 40, "xrgb exact trimmed x");
        check_int(rects[0].y, 20, "xrgb exact trimmed y");
        check_int(rects[0].w, 1, "xrgb exact trimmed w");
        check_int(rects[0].h, 1, "xrgb exact trimmed h");
        check_int(scratch[((size_t)20 * (size_t)w + 40u) * 3u + 0], 0xAA, "xrgb updated R");
        check_int(scratch[((size_t)20 * (size_t)w + 40u) * 3u + 1], 0xBB, "xrgb updated G");
        check_int(scratch[((size_t)20 * (size_t)w + 40u) * 3u + 2], 0xCC, "xrgb updated B");

        /* Second call must report NONE because scratch was updated in-place */
        res = kops_convert_xrgb_and_diff(xrgb, w * 4, scratch, w, h, false, 32, 0.90f,
                                         rects, 16, &count, &bbox);
        check_int((int)res, (int)KOPS_DIFF_NONE, "xrgb repeat -> NONE");

        /* ARGB8888 -> RGBA32 fused path */
        {
            uint8_t *rgba_scratch = (uint8_t *)calloc((size_t)w * (size_t)h * 4u, 1);
            res = kops_convert_xrgb_and_diff(xrgb, w * 4, rgba_scratch, w, h, true, 32, 0.90f,
                                             rects, 16, &count, &bbox);
            check_int((int)res, (int)KOPS_DIFF_RECT, "argb single pixel -> RECT");
            check_int(rects[0].x, 40, "argb exact trimmed x");
            check_int(rects[0].w, 1, "argb exact trimmed w");
            check_int(rgba_scratch[off + 0], 0xAA, "argb updated R");
            check_int(rgba_scratch[off + 1], 0xBB, "argb updated G");
            check_int(rgba_scratch[off + 2], 0xCC, "argb updated B");
            check_int(rgba_scratch[off + 3], 0xFF, "argb updated A");
            res = kops_convert_xrgb_and_diff(xrgb, w * 4, rgba_scratch, w, h, true, 32, 0.90f,
                                             rects, 16, &count, &bbox);
            check_int((int)res, (int)KOPS_DIFF_NONE, "argb repeat -> NONE");
            free(rgba_scratch);
        }
        free(xrgb);
        free(scratch);
    }

    free(a);
    free(b);
}

static void test_compress_roundtrip(void)
{
    kops_encoder *enc = kops_encoder_create(3);
    const int32_t w = 640, h = 480;
    const size_t full_len = (size_t)w * (size_t)h * 3u;
    uint8_t *fb = (uint8_t *)malloc(full_len);
    uint8_t *dec = (uint8_t *)malloc(full_len);
    const uint8_t *zptr = NULL;
    size_t zlen = 0;
    uLongf dlen;

    check(enc != NULL, "encoder create");
    fill_pattern(fb, w, h, 3, 0, 0);

    /* Large buffer (>= 224 KB) -> parallel multi-slice zlib */
    check(kops_compress_zlib(enc, fb, full_len, &zptr, &zlen), "parallel zlib compress");
    check(zlen > 0 && zlen < full_len, "parallel zlib compressed smaller");
    dlen = (uLongf)full_len;
    check_int(uncompress(dec, &dlen, zptr, (uLong)zlen), Z_OK, "parallel zlib inflate OK");
    check_int((int64_t)dlen, (int64_t)full_len, "parallel zlib inflate len");
    check(memcmp(fb, dec, full_len) == 0, "parallel zlib exact roundtrip");

    /* Strided sub-rect >= 224 KB -> zero-copy strided parallel zlib */
    {
        kops_rect r = { 80, 40, 400, 320 }; /* 384 KB */
        const size_t rlen = (size_t)r.w * (size_t)r.h * 3u;
        uint8_t *packed = (uint8_t *)malloc(rlen);
        size_t plen = 0;
        check(kops_pack_rect(fb, w, h, 3, &r, packed, rlen, &plen), "pack ref rect");
        check(kops_compress_rect_strided(enc, fb, w, h, 3, &r, &zptr, &zlen), "strided parallel zlib");
        dlen = (uLongf)rlen;
        check_int(uncompress(dec, &dlen, zptr, (uLong)zlen), Z_OK, "strided inflate OK");
        check(memcmp(packed, dec, rlen) == 0, "strided exact roundtrip");
        free(packed);
    }

    /* Small rect (< 224 KB) -> single-thread libdeflate */
    {
        kops_rect r = { 10, 10, 64, 64 }; /* 12 KB */
        const size_t rlen = (size_t)r.w * (size_t)r.h * 3u;
        uint8_t *packed = (uint8_t *)malloc(rlen);
        size_t plen = 0;
        check(kops_pack_rect(fb, w, h, 3, &r, packed, rlen, &plen), "pack small rect");
        check(kops_compress_rect_strided(enc, fb, w, h, 3, &r, &zptr, &zlen), "small rect compress");
        dlen = (uLongf)rlen;
        check_int(uncompress(dec, &dlen, zptr, (uLong)zlen), Z_OK, "small inflate OK");
        check(memcmp(packed, dec, rlen) == 0, "small exact roundtrip");
        free(packed);
    }

    free(fb);
    free(dec);
    kops_encoder_destroy(enc);
}

static void test_scroll_and_compose_pipeline(void)
{
    const int32_t w = 640, h = 480;
    const size_t len = (size_t)w * (size_t)h * 3u;
    uint8_t *f0 = (uint8_t *)malloc(len);
    uint8_t *f1 = (uint8_t *)malloc(len);
    uint8_t *f2 = (uint8_t *)malloc(len);
    int32_t dx = 0, dy = 0;
    float conf = 0.0f;
    kops_encoder *enc = kops_encoder_create(3);
    kops_caps caps;
    const char *apc = NULL;
    size_t apc_len = 0;
    kops_stats st;

    kops_caps_default(&caps);

    /* Vertical scroll down by +16 px + a fixed foreground sprite */
    fill_pattern(f0, w, h, 3, 0, 0);
    fill_pattern(f1, w, h, 3, 0, 16);
    draw_box(f0, w, h, 3, 300, 220, 32, 32, 255, 0, 0);
    draw_box(f1, w, h, 3, 300, 220, 32, 32, 255, 0, 0);

    check(kops_detect_scroll(f0, f1, w, h, 3, NULL, &dx, &dy, &conf), "detect vertical scroll");
    check_int(dx, 0, "vertical scroll dx == 0");
    check_int(dy, 16, "vertical scroll dy == 16");
    check(conf > 0.90f, "vertical scroll high confidence");

    /* Horizontal scroll left by -12 px (side-scroller) */
    fill_pattern(f2, w, h, 3, -12, 0);
    check(kops_detect_scroll(f0, f2, w, h, 3, NULL, &dx, &dy, &conf), "detect horizontal scroll");
    check_int(dx, -12, "horizontal scroll dx == -12");
    check_int(dy, 0, "horizontal scroll dy == 0");

    /* Full stateful pipeline: f0 full -> f0 skip -> f1 scroll compose (1->2) -> f1->f2 scroll compose (2->1) */
    check(kops_encode_frame(enc, 42, NULL, f0, w, h, 3, &caps, &apc, &apc_len, &st), "encode full");
    check_int((int)st.mode, (int)KOPS_MODE_FULL_DIRECT, "mode FULL_DIRECT");
    check(strstr(apc, "\x1b_Ga=T,") != NULL, "contains a=T");

    check(kops_encode_frame(enc, 42, f0, f0, w, h, 3, &caps, &apc, &apc_len, &st), "encode skip");
    check_int((int)st.mode, (int)KOPS_MODE_SKIP, "mode SKIP");
    check_int((int64_t)apc_len, 0, "skip outputs 0 bytes");

    check(kops_encode_frame(enc, 42, f0, f1, w, h, 3, &caps, &apc, &apc_len, &st), "encode scroll 1->2");
    check_int((int)st.mode, (int)KOPS_MODE_SCROLL_COMPOSE, "mode SCROLL_COMPOSE 1->2");
    check_int(st.scroll_dy, 16, "stats scroll_dy == 16");
    check(strstr(apc, "\x1b_Ga=c,i=42,r=1,c=2,w=640,h=464,y=16,C=1,q=2\x1b\\") != NULL,
          "a=c r=1->c=2 exact keys");
    check(strstr(apc, "\x1b_Ga=a,i=42,c=2,s=1,q=2\x1b\\") != NULL, "a=a selects frame 2");
    check(st.raw_bytes < len / 4u, "scroll compose raw_bytes << full frame");

    /* Next scroll step: f1 -> f1_next (+16 more) must ping-pong r=2 -> c=1 */
    fill_pattern(f2, w, h, 3, 0, 32);
    check(kops_encode_frame(enc, 42, f1, f2, w, h, 3, &caps, &apc, &apc_len, &st), "encode scroll 2->1");
    check_int((int)st.mode, (int)KOPS_MODE_SCROLL_COMPOSE, "mode SCROLL_COMPOSE 2->1");
    check(strstr(apc, "\x1b_Ga=c,i=42,r=2,c=1,w=640,h=464,y=16,C=1,q=2\x1b\\") != NULL,
          "a=c r=2->c=1 ping-pong exact keys");
    check(strstr(apc, "\x1b_Ga=a,i=42,c=1,s=1,q=2\x1b\\") != NULL, "a=a selects frame 1");

    /* Storage-cap guard: Rex 10 MB cap disables 2-frame a=c when 2*w*h*4 > storage_bytes */
    caps.storage_bytes = 1000000u; /* 1 MB < 2 * 640*480*4 = 2.45 MB */
    kops_encoder_reset(enc);
    check(kops_encode_frame(enc, 43, f0, f1, w, h, 3, &caps, &apc, &apc_len, &st), "storage-capped scroll");
    check(st.mode != KOPS_MODE_SCROLL_COMPOSE, "storage cap prevents OOM a=c");

    /* Adaptive backoff: 4 non-scrolling large frames skip probing on frame 5 (scroll_ns == 0),
     * then re-engage automatically on the 30th frame when scrolling resumes. */
    {
        uint8_t *solid_a = (uint8_t *)malloc(len);
        uint8_t *solid_b = (uint8_t *)malloc(len);
        int k;
        memset(solid_a, 0x20, len);
        memset(solid_b, 0x90, len);
        kops_caps_default(&caps);
        kops_encoder_reset(enc);
        for (k = 0; k < 4; ++k) {
            check(kops_encode_frame(enc, 44, solid_a, solid_b, w, h, 3, &caps, &apc, &apc_len, &st),
                  "backoff warmup miss");
            check(st.scroll_ns > 0u, "first 4 large frames probe scroll");
        }
        /* Frame 5 (miss_streak == 4): skipped completely */
        check(kops_encode_frame(enc, 44, solid_a, solid_b, w, h, 3, &caps, &apc, &apc_len, &st),
              "backoff skip frame 5");
        check_int((int64_t)st.scroll_ns, 0, "backoff skips scroll probe after 4 misses");
        /* Advance to miss_streak == 30 -> periodic re-probe catches a real scroll */
        for (k = 5; k < 30; ++k) {
            check(kops_encode_frame(enc, 44, solid_a, solid_b, w, h, 3, &caps, &apc, &apc_len, &st),
                  "backoff idle frame");
        }
        check(kops_encode_frame(enc, 44, f0, f1, w, h, 3, &caps, &apc, &apc_len, &st),
              "backoff re-probe catches real scroll");
        check_int((int)st.mode, (int)KOPS_MODE_SCROLL_COMPOSE, "re-probe engages a=c scroll compose");
        free(solid_a);
        free(solid_b);
    }

    free(f0);
    free(f1);
    free(f2);
    kops_encoder_destroy(enc);
}

static void draw_sparse_chart(uint8_t *fb, int32_t w, int32_t h, int32_t shift_x, bool dot_bright)
{
    int32_t y, x;
    /* Dark Tokyo Night card background (#1A1B26) */
    for (y = 0; y < h; ++y) {
        for (x = 0; x < w; ++x) {
            uint8_t *p = fb + ((size_t)y * (size_t)w + (size_t)x) * 3u;
            p[0] = 0x1A; p[1] = 0x1B; p[2] = 0x26;
        }
    }
    /* Stationary chrome: header bar, left Y-axis ticks, footer */
    draw_box(fb, w, h, 3, 24, 20, w - 48, 28, 0x2F, 0x33, 0x4D);
    draw_box(fb, w, h, 3, 24, 120, 56, 380, 0x24, 0x28, 0x3B);
    draw_box(fb, w, h, 3, 24, h - 46, w - 48, 24, 0x24, 0x28, 0x3B);

    /* Plot well: x in [100, 880), y in [120, 500) */
    const int32_t px0 = 100, py0 = 120, px1 = 880, py1 = 500;
    /* 4 subtle horizontal gridlines */
    for (int g = 0; g <= 4; ++g) {
        const int32_t gy = py0 + (g * (py1 - py0 - 1)) / 4;
        for (x = px0; x < px1; ++x) {
            uint8_t *p = fb + ((size_t)gy * (size_t)w + (size_t)x) * 3u;
            p[0] = 0x34; p[1] = 0x3A; p[2] = 0x56;
        }
    }
    /* Sparse 3px curve + subtle area fill shifting left by shift_x */
    for (x = px0; x < px1 - 36; ++x) {
        const int32_t sx = x - shift_x;
        /* Smooth multi-frequency wave */
        const int32_t wave = ((sx * 7) % 180) - 90;
        const int32_t tri = wave < 0 ? -wave : wave;
        const int32_t cy = py0 + 130 + tri + ((sx / 37) % 5) * 14;
        for (y = cy; y < py1 - 1; ++y) {
            if (y < py0 || y >= py1) { continue; }
            uint8_t *p = fb + ((size_t)y * (size_t)w + (size_t)x) * 3u;
            if (y <= cy + 2) {
                /* Bright rose curve stroke (#F7768E) */
                p[0] = 0xF7; p[1] = 0x76; p[2] = 0x8E;
            } else {
                /* Subtle vertical area gradient */
                const int32_t dist = y - cy;
                const int32_t fade = dist < 160 ? (160 - dist) / 4 : 0;
                p[0] = (uint8_t)(0x1A + fade);
                p[1] = (uint8_t)(0x1B + fade / 3);
                p[2] = (uint8_t)(0x26 + fade / 2);
            }
        }
    }
    /* Pulsing live beacon dot at right edge of plot well */
    draw_box(fb, w, h, 3, px1 - 24, py0 + 180, 12, 12,
             dot_bright ? 0xFF : 0xCC, dot_bright ? 0x99 : 0x55, dot_bright ? 0xAA : 0x70);
}

static void test_sparse_dark_chart_scroll(void)
{
    const int32_t w = 960, h = 600;
    const size_t len = (size_t)w * (size_t)h * 3u;
    uint8_t *c0 = (uint8_t *)malloc(len);
    uint8_t *c1 = (uint8_t *)malloc(len);
    uint8_t *c_static = (uint8_t *)malloc(len);
    kops_rect plot_roi = { 100, 120, 780, 380 };
    int32_t dx = 0, dy = 0;
    float conf = 0.0f;
    kops_encoder *enc = kops_encoder_create(3);
    kops_caps caps;
    const char *apc = NULL;
    size_t apc_len = 0;
    kops_stats st;

    kops_caps_default(&caps);
    draw_sparse_chart(c0, w, h, 0, false);
    draw_sparse_chart(c1, w, h, -2, true);
    draw_sparse_chart(c_static, w, h, 0, true);

    /* Sparse dark chart shifting left by -2 px inside ROI must be detected! */
    check(kops_detect_scroll(c0, c1, w, h, 3, &plot_roi, &dx, &dy, &conf),
          "detect sparse dark chart horizontal scroll");
    check_int(dx, -2, "sparse chart dx == -2");
    check_int(dy, 0, "sparse chart dy == 0");

    /* Non-scrolling dark chart with only a pulsing beacon must NOT report scroll */
    check(!kops_detect_scroll(c0, c_static, w, h, 3, &plot_roi, &dx, &dy, &conf),
          "static sparse chart with pulsing dot is not scroll");

    /* Full encoder pipeline on sparse chart must pick ROI-scoped SCROLL_COMPOSE */
    check(kops_encode_frame(enc, 77, NULL, c0, w, h, 3, &caps, &apc, &apc_len, &st),
          "sparse chart full frame");
    check(kops_encode_frame(enc, 77, c0, c1, w, h, 3, &caps, &apc, &apc_len, &st),
          "sparse chart scroll frame");
    check_int((int)st.mode, (int)KOPS_MODE_SCROLL_COMPOSE, "sparse chart uses SCROLL_COMPOSE");
    check_int(st.scroll_dx, -2, "sparse chart stats scroll_dx == -2");
    check_int(st.scroll_dy, 0, "sparse chart stats scroll_dy == 0");
    check(strstr(apc, "\x1b_Ga=c,i=77,r=1,c=2,w=960,h=600,C=1,q=2\x1b\\") != NULL,
          "sparse chart emits full-frame base a=c");
    check(st.raw_bytes < (size_t)(780 * 380 * 3) / 4u,
          "sparse chart ROI scroll cuts raw_bytes by > 75%");

    free(c0);
    free(c1);
    free(c_static);
    kops_encoder_destroy(enc);
}

static void test_phase2_transport_tmux_and_inplace_scroll(void)
{
    /* 1. tmux DCS passthrough wrapper */
    {
        const char *apc = "\x1b_Gi=1,a=d,d=I,q=2\x1b\\";
        char wrapped[128];
        size_t n = kops_wrap_tmux_dcs(apc, strlen(apc), wrapped, sizeof(wrapped));
        check(n > 0, "tmux wrap succeeds");
        check(strcmp(wrapped, "\x1bPtmux;\x1b\x1b_Gi=1,a=d,d=I,q=2\x1b\x1b\\\x1b\\") == 0,
              "tmux wrap doubles ESC and frames DCS");
    }

    /* 2. Single-frame disjoint-strip a=c in kops_encode_frame (1-frame fits, 2-frame exceeds cap) */
    {
        const int32_t w = 640, h = 480;
        const size_t len = (size_t)w * (size_t)h * 3u;
        uint8_t *f0 = (uint8_t *)malloc(len);
        uint8_t *f1 = (uint8_t *)malloc(len);
        kops_encoder *enc = kops_encoder_create(3);
        kops_caps caps;
        const char *apc = NULL;
        size_t apc_len = 0;
        kops_stats st;

        fill_pattern(f0, w, h, 3, 0, 0);
        fill_pattern(f1, w, h, 3, -8, 0);
        kops_caps_default(&caps);
        /* 1 frame RGBA = 1.23 MB, 2 frames = 2.46 MB -> cap at 1.8 MB forces 1-frame A=C 1F! */
        caps.storage_bytes = 1800000u;

        check(kops_encode_frame(enc, 55, NULL, f0, w, h, 3, &caps, &apc, &apc_len, &st), "1F full");
        check(kops_encode_frame(enc, 55, f0, f1, w, h, 3, &caps, &apc, &apc_len, &st), "1F scroll");
        check_int((int)st.mode, (int)KOPS_MODE_SCROLL_COMPOSE, "1F scroll uses SCROLL_COMPOSE");
        check_int(st.scroll_dx, -8, "1F scroll dx == -8");
        check(strstr(apc, "\x1b_Ga=c,i=55,r=1,c=1,") != NULL, "1F scroll uses r=1,c=1 in-place strips");
        check(strstr(apc, "\x1b_Ga=a,") == NULL, "1F scroll emits no a=a frame flip");
        check(st.raw_bytes < len / 8u, "1F scroll uploads only newly exposed edge");

        /* tmux passthrough + transient N=1 + single-rect coalesce on multi-box dirty */
        {
            uint8_t *b0 = (uint8_t *)calloc(len, 1);
            uint8_t *b1 = (uint8_t *)calloc(len, 1);
            draw_box(b1, w, h, 3, 16, 16, 20, 20, 250, 40, 40);
            draw_box(b1, w, h, 3, 500, 360, 20, 20, 40, 250, 40);
            kops_caps_default(&caps);
            caps.tmux_passthrough = true;
            caps.transient_images = true;
            caps.deletes_before_replace = true;
            kops_encoder_reset(enc);
            check(kops_encode_frame(enc, 56, NULL, b0, w, h, 3, &caps, &apc, &apc_len, &st), "tmux full");
            check(strstr(apc, "\x1bPtmux;") != NULL, "tmux full wrapped in DCS");
            check(strstr(apc, ",N=1,") != NULL, "transient N=1 key present");
            check(kops_encode_frame(enc, 56, b0, b1, w, h, 3, &caps, &apc, &apc_len, &st), "tmux dirty");
            check_int(st.rect_count, 1, "tmux coalesces multi-rect a=f to 1 edit");
            check(strstr(apc, "\x1bPtmux;") != NULL, "tmux dirty wrapped in DCS");
            free(b0);
            free(b1);
        }

        free(f0);
        free(f1);
        kops_encoder_destroy(enc);
    }

    /* 3. Pre-faulted SHM pool + temp-file t=t transmit (POSIX) */
#ifndef _WIN32
    {
        kops_shm_pool *pool = kops_shm_pool_create();
        kops_shm_region reg;
        uint8_t px[64 * 64 * 3];
        char apc[512];
        size_t n;
        memset(px, 0x5A, sizeof(px));
        check(pool != NULL, "shm pool create");
        if (kops_shm_pool_acquire(pool, sizeof(px), &reg)) {
            check(reg.data != NULL && reg.len >= sizeof(px), "shm pool region valid");
            kops_shm_region_abort(&reg);
        }
        kops_shm_pool_destroy(pool);

        n = kops_emit_temp_file_transmit(apc, sizeof(apc), 88, px, 64, 64, 3, true, 0, 0, true);
        check(n > 0, "t=t temp file transmit succeeds");
        check(strstr(apc, ",t=t,") != NULL, "t=t medium key present");
        check(strstr(apc, ",N=1,") != NULL, "t=t transient N=1 present");
    }
#endif
}

static bool test_stripe_cb(int64_t stripe_idx, int64_t doc_y0, int32_t w, int32_t h,
                           uint8_t *dst_pixels, void *userdata)
{
    int32_t *calls = (int32_t *)userdata;
    const size_t n = (size_t)w * (size_t)h * 4u;
    (void)doc_y0;
    (*calls)++;
    memset(dst_pixels, (int)((stripe_idx * 37 + 19) & 0xFF), n);
    return true;
}

static void test_phase3_stripes_and_zpatches(void)
{
    /* 1. Placement-repositioned scroll-stripe layer (cache hit on scroll-back + Rex keep_screens=0 eviction) */
    {
        kops_stripe_cfg cfg;
        kops_stripe_layer *layer;
        kops_encoder *enc = kops_encoder_create(3);
        kops_caps caps;
        const char *apc = NULL;
        size_t apc_len = 0;
        kops_stripe_stats st;
        int32_t render_calls = 0;

        memset(&cfg, 0, sizeof(cfg));
        cfg.viewport = (kops_rect){ 20, 40, 640, 384 }; /* 3 full 128px stripes */
        cfg.cell_w = 10;
        cfg.cell_h = 20;
        cfg.stripe_px = 128;
        cfg.keep_screens = 2;
        cfg.bpp = 4;

        kops_caps_default(&caps);
        caps.shm = false;
        layer = kops_stripe_layer_create(&cfg);
        check(layer != NULL, "stripe layer create");

        /* Initial draw at scroll_y = 0 -> uploads 3 stripes (0, 1, 2) */
        check(kops_stripe_layer_present(layer, enc, 0, 2048, test_stripe_cb, &render_calls,
                                        &caps, &apc, &apc_len, &st), "stripe initial present");
        check_int(st.visible_stripes, 3, "initial visible == 3");
        check_int(st.uploaded_stripes, 3, "initial uploaded == 3");
        check_int(render_calls, 3, "render_cb called 3 times");
        check(strstr(apc, "\x1b_Ga=p,i=1000000,p=1,C=1,w=640,h=128") != NULL, "stripe 0 placed");

        /* Identical scroll_y = 0 -> 0 uploads, 0 repositions */
        check(kops_stripe_layer_present(layer, enc, 0, 2048, test_stripe_cb, &render_calls,
                                        &caps, &apc, &apc_len, &st), "stripe idle present");
        check_int(st.uploaded_stripes, 0, "idle uploaded == 0");
        check_int(st.repositioned_stripes, 0, "idle repositioned == 0");
        check_int((int64_t)apc_len, 0, "idle emits 0 wire bytes");

        /* Scroll down 192 px -> visible stripes 1, 2, 3, 4 (only 3 & 4 uploaded; 0 unplaced via d=i, kept cached!) */
        check(kops_stripe_layer_present(layer, enc, 192, 2048, test_stripe_cb, &render_calls,
                                        &caps, &apc, &apc_len, &st), "stripe scroll down");
        check_int(st.visible_stripes, 4, "scroll down visible == 4");
        check_int(st.uploaded_stripes, 2, "scroll down uploads only 2 new stripes");
        check_int(st.evicted_stripes, 0, "keep_screens=2 keeps stripe 0 cached");
        check(strstr(apc, "a=d,d=i,i=1000000,p=1") != NULL, "stripe 0 unplaced via d=i");
        check(strstr(apc, ",y=64,w=640,h=64") != NULL, "top stripe cropped y=64,h=64");

        /* Scroll back up to 0 -> 0 uploads (stripe 0 was cached in terminal RAM!) */
        check(kops_stripe_layer_present(layer, enc, 0, 2048, test_stripe_cb, &render_calls,
                                        &caps, &apc, &apc_len, &st), "stripe scroll back");
        check_int(st.uploaded_stripes, 0, "scroll back uploads 0 stripes (100% cache hit)");
        check_int(st.raw_bytes, 0, "scroll back raw_bytes == 0");

        /* Clear deletes all resident stripes */
        check(kops_stripe_layer_clear(layer, enc, &caps, &apc, &apc_len), "stripe clear");
        check(strstr(apc, "a=d,d=I,i=1000000") != NULL, "clear deletes image IDs");
        kops_stripe_layer_destroy(layer);

        /* Rex profile (keep_screens = 0) immediately evicts off-screen stripes */
        cfg.keep_screens = 0;
        layer = kops_stripe_layer_create(&cfg);
        check(kops_stripe_layer_present(layer, enc, 0, 2048, test_stripe_cb, &render_calls,
                                        &caps, &apc, &apc_len, &st), "rex stripe draw 0");
        check(kops_stripe_layer_present(layer, enc, 256, 2048, test_stripe_cb, &render_calls,
                                        &caps, &apc, &apc_len, &st), "rex stripe scroll 256");
        check_int(st.evicted_stripes, 2, "keep_screens=0 immediately evicts stripes 0 & 1");
        kops_stripe_layer_destroy(layer);
        kops_encoder_destroy(enc);
    }

    /* 2. Z-stacked a=T patch fallback (Ghostty 1.2-1.3 / WezTerm where frame_edit == false) */
    {
        const int32_t w = 320, h = 240;
        const size_t len = (size_t)w * (size_t)h * 3u;
        uint8_t *f0 = (uint8_t *)calloc(len, 1);
        uint8_t *f1 = (uint8_t *)calloc(len, 1);
        uint8_t *f2 = (uint8_t *)calloc(len, 1);
        kops_encoder *enc = kops_encoder_create(3);
        kops_caps caps;
        const char *apc = NULL;
        size_t apc_len = 0;
        kops_stats st;

        kops_caps_default(&caps);
        caps.frame_edit = false;
        caps.z_index_patches = true;
        caps.deletes_before_replace = true;
        caps.cell_w = 10;
        caps.cell_h = 20;

        check(kops_encode_frame(enc, 10, NULL, f0, w, h, 3, &caps, &apc, &apc_len, &st), "zpatch full");
        check_int((int)st.mode, (int)KOPS_MODE_FULL_DIRECT, "zpatch initial full");

        draw_box(f1, w, h, 3, 25, 45, 30, 20, 220, 80, 30);
        check(kops_encode_frame(enc, 10, f0, f1, w, h, 3, &caps, &apc, &apc_len, &st), "zpatch delta 1");
        check_int((int)st.mode, (int)KOPS_MODE_Z_PATCH, "zpatch mode KOPS_MODE_Z_PATCH");
        check(strstr(apc, ",i=1010,") != NULL, "zpatch allocates pool ID 1010");
        check(strstr(apc, ",X=5,Y=5,z=2,") != NULL, "zpatch exact sub-cell offset and z=2");

        /* Larger box covering the previous box must reuse ID 1010 at z=3 */
        memcpy(f2, f1, len);
        draw_box(f2, w, h, 3, 20, 40, 44, 34, 30, 180, 220);
        check(kops_encode_frame(enc, 10, f1, f2, w, h, 3, &caps, &apc, &apc_len, &st), "zpatch cover reuse");
        check_int((int)st.mode, (int)KOPS_MODE_Z_PATCH, "zpatch reuse stays Z_PATCH");
        check(strstr(apc, ",i=1010,") != NULL, "zpatch reuses covered ID 1010");
        check(strstr(apc, ",z=3,") != NULL, "zpatch increments z=3");

        free(f0);
        free(f1);
        free(f2);
        kops_encoder_destroy(enc);
    }
}

static void test_base64_parity(void)
{
    static const char tbl[65] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    uint8_t src[512];
    char got[1024];
    char exp[1024];
    size_t n, i;
    for (i = 0; i < sizeof(src); ++i) {
        src[i] = (uint8_t)((i * 73u + 19u) & 0xFFu);
    }
    for (n = 0; n <= 300u; ++n) {
        size_t o = 0;
        const size_t got_n = kops_base64_encode(src, n, got, sizeof(got));
        for (i = 0; i + 3u <= n; i += 3u) {
            const uint32_t v = ((uint32_t)src[i] << 16) | ((uint32_t)src[i + 1] << 8) | (uint32_t)src[i + 2];
            exp[o++] = tbl[(v >> 18) & 63u];
            exp[o++] = tbl[(v >> 12) & 63u];
            exp[o++] = tbl[(v >> 6) & 63u];
            exp[o++] = tbl[v & 63u];
        }
        if (i < n) {
            const uint32_t b0 = src[i];
            const uint32_t b1 = (i + 1u < n) ? src[i + 1] : 0u;
            const uint32_t v = (b0 << 16) | (b1 << 8);
            exp[o++] = tbl[(v >> 18) & 63u];
            exp[o++] = tbl[(v >> 12) & 63u];
            exp[o++] = (i + 1u < n) ? tbl[(v >> 6) & 63u] : '=';
            exp[o++] = '=';
        }
        check(got_n == o, "base64 length match");
        if (o > 0) {
            check(memcmp(got, exp, o) == 0, "base64 NEON == scalar reference");
        }
    }
}

static bool noop_stripe_render(int64_t stripe_idx, int64_t doc_y0,
                               int32_t w, int32_t h,
                               uint8_t *dst_pixels, void *userdata)
{
    (void)stripe_idx; (void)doc_y0; (void)userdata;
    memset(dst_pixels, 0x42, (size_t)w * (size_t)h * 3u);
    return true;
}

static void test_adversarial_boundaries(void)
{
    char tiny[128];
    const uint8_t sample[64] = { 1, 2, 3, 4, 5, 6, 7, 8 };
    size_t cap;
    kops_rect box = { 0, 0, 128, 64 };
    kops_rect bad_box = { 0, 0, 0, -5 };
    int32_t dx = 0, dy = 0;
    float conf = 0.0f;

    /* NULL and zero-capacity guards across all formatters */
    check(kops_base64_encode(NULL, 10, tiny, sizeof(tiny)) == 0, "b64 NULL src -> 0");
    check(kops_base64_encode(sample, 10, NULL, sizeof(tiny)) == 0, "b64 NULL dst -> 0");
    check(kops_base64_encode(sample, 10, tiny, 4) == 0, "b64 undersized cap -> 0");
    check(kops_format_compose_apc(NULL, 128, 1, 1, 2, 0, 0, 0, 0, 10, 10) == 0, "compose NULL dst");
    check(kops_format_compose_apc(tiny, sizeof(tiny), 0, 1, 2, 0, 0, 0, 0, 10, 10) == 0, "compose id=0");
    check(kops_format_compose_apc(tiny, sizeof(tiny), 1, 1, 2, 0, 0, 0, 0, 0, 10) == 0, "compose w=0");
    check(kops_format_place_crop_apc(NULL, 128, 1, 1, 1, 1, 0, 0, 10, 10, 0, 0, 0) == 0, "place_crop NULL");
    check(kops_wrap_tmux_dcs(NULL, 10, tiny, sizeof(tiny)) == 0, "tmux wrap NULL");
    check(kops_emit_inplace_scroll_apcs(tiny, sizeof(tiny), 1, 1, &bad_box, -4, 0) == 0, "inplace bad box");
    check(kops_emit_inplace_scroll_apcs(tiny, sizeof(tiny), 1, 1, &box, 0, 0) == 0, "inplace dx=dy=0");
    check(kops_emit_inplace_scroll_apcs(tiny, sizeof(tiny), 1, 1, &box, 4, 4) == 0, "inplace diagonal rejected");
    check(!kops_detect_scroll(NULL, sample, 128, 64, 3, NULL, &dx, &dy, &conf), "detect_scroll NULL");
    check(!kops_detect_scroll(sample, sample, 16, 16, 5, NULL, &dx, &dy, &conf), "detect_scroll bad bpp");

    /* Sweeping every undersized buffer capacity 0..127 must never OOB write (ASan verified) */
    for (cap = 0; cap < sizeof(tiny); ++cap) {
        size_t n1 = kops_format_compose_apc(tiny, cap, 42, 1, 2, 12, 34, 56, 78, 640, 480);
        size_t n2 = kops_format_place_crop_apc(tiny, cap, 42, 1, 3, 4, 10, 20, 100, 50, 2, 3, 5);
        size_t n3 = kops_wrap_tmux_dcs("\x1b_Ga=d,d=A\x1b\\", 13u, tiny, cap);
        check(n1 <= cap && n2 <= cap && n3 <= cap, "formatter never exceeds dst_cap");
    }

    /* StripeLayer extreme/invalid inputs */
    {
        kops_stripe_cfg cfg;
        kops_stripe_cfg bad;
        kops_stripe_layer *sl;
        kops_encoder *enc = kops_encoder_create(1);
        kops_caps caps;
        const char *apc = NULL;
        size_t apc_len = 0;
        kops_stripe_stats st;

        memset(&cfg, 0, sizeof(cfg));
        cfg.viewport.x = 0; cfg.viewport.y = 0; cfg.viewport.w = 128; cfg.viewport.h = 64;
        cfg.cell_w = 16; cfg.cell_h = 16; cfg.stripe_px = 32; cfg.keep_screens = 0;
        cfg.base_image_id = 500; cfg.bpp = 3;
        sl = kops_stripe_layer_create(&cfg);
        check(sl != NULL, "stripe layer create keep_screens=0");
        check(kops_stripe_layer_create(NULL) == NULL, "stripe layer NULL cfg rejected");
        bad = cfg; bad.viewport.w = 0;
        check(kops_stripe_layer_create(&bad) == NULL, "stripe layer w=0 rejected");
        bad = cfg; bad.cell_w = 0;
        check(kops_stripe_layer_create(&bad) == NULL, "stripe layer cell_w=0 rejected");

        kops_caps_default(&caps);
        check(kops_stripe_layer_present(sl, enc, -100, 256, noop_stripe_render, NULL, &caps, &apc, &apc_len, &st),
              "stripe layer negative scroll_y clamped safely");
        check(kops_stripe_layer_present(sl, enc, 999999, 256, noop_stripe_render, NULL, &caps, &apc, &apc_len, &st),
              "stripe layer huge scroll_y clamped safely");
        kops_stripe_layer_destroy(sl);
        kops_encoder_destroy(enc);
    }
}

static void test_min_bloat_clustering_and_roi_diff(void)
{
    /* 1. Two distant sparse bursts (> 64 and > 256 rects) must cluster cleanly
     *    without collapsing into one giant bounding box, and cover 100% of inputs. */
    kops_rect sparks[300];
    kops_rect out[16];
    int32_t i, j, cn;
    size_t total_px = 0;
    for (i = 0; i < 150; ++i) {
        sparks[i].x = 80 + (i % 15) * 14;
        sparks[i].y = 80 + (i / 15) * 14;
        sparks[i].w = 6;
        sparks[i].h = 6;
    }
    for (i = 0; i < 150; ++i) {
        sparks[150 + i].x = 640 + (i % 15) * 14;
        sparks[150 + i].y = 700 + (i / 15) * 14;
        sparks[150 + i].w = 6;
        sparks[150 + i].h = 6;
    }
    cn = kops_coalesce_rects(960, 1080, sparks, 300, 4, 0u, out, 14);
    check(cn >= 2 && cn <= 14, "min-bloat clustering keeps disjoint bursts separate");
    for (j = 0; j < cn; ++j) {
        total_px += (size_t)out[j].w * (size_t)out[j].h;
    }
    /* Single union bbox would be ~770x760 = 585,200 px; two bursts are ~90,000 px. */
    check(total_px < 200000u, "min-bloat clustering avoids single-bbox explosion");
    for (i = 0; i < 300; ++i) {
        bool covered = false;
        for (j = 0; j < cn; ++j) {
            if (sparks[i].x >= out[j].x &&
                sparks[i].y >= out[j].y &&
                sparks[i].x + sparks[i].w <= out[j].x + out[j].w &&
                sparks[i].y + sparks[i].h <= out[j].y + out[j].h) {
                covered = true;
                break;
            }
        }
        if (!covered) {
            check(false, "every spark covered after >256 overflow clustering");
            break;
        }
    }

    /* 2. ROI-scoped kops_convert_xrgb_and_diff_roi: 100 sparse dots inside a
     *    600x800 ROI on a 949x1080 surface must carve tight clusters in FB coords
     *    and never touch scratch pixels outside the ROI. */
    {
        const int32_t W = 949, H = 1080;
        const size_t xrgb_sz = (size_t)W * (size_t)H * 4u;
        const size_t rgb_sz = (size_t)W * (size_t)H * 3u;
        uint8_t *src = (uint8_t *)calloc(1, xrgb_sz);
        uint8_t *scratch = (uint8_t *)calloc(1, rgb_sz);
        kops_rect roi = { 100, 120, 660, 820 };
        kops_rect drects[14];
        kops_rect bbox;
        int32_t dn = 0;
        kops_diff_outcome oc;
        check(src != NULL && scratch != NULL, "alloc ROI diff test buffers");
        if (src && scratch) {
            /* Mark a pixel OUTSIDE roi in src so we verify ROI does not scan/write it */
            src[(size_t)(10 * W + 10) * 4u + 2u] = 0xABu;
            /* Place 80 sparse 4x4 sparks in two distant clusters inside roi (> 64 spans!) */
            for (i = 0; i < 40; ++i) {
                int32_t sx = 120 + (i % 8) * 35;
                int32_t sy = 140 + (i / 8) * 35;
                src[((size_t)sy * (size_t)W + (size_t)sx) * 4u + 2u] = 0xFFu;
                src[((size_t)sy * (size_t)W + (size_t)sx) * 4u + 1u] = 0x80u;
            }
            for (i = 0; i < 40; ++i) {
                int32_t sx = 460 + (i % 8) * 35;
                int32_t sy = 680 + (i / 8) * 35;
                src[((size_t)sy * (size_t)W + (size_t)sx) * 4u + 0u] = 0xFFu;
            }
            oc = kops_convert_xrgb_and_diff_roi(src, W * 4, scratch, W, H, false,
                                                &roi, 32, 0.45f, drects, 14, &dn, &bbox);
            check(oc == KOPS_DIFF_RECT, "ROI sparse dots return KOPS_DIFF_RECT");
            check(dn >= 2 && dn <= 14, "ROI diff produces 2..14 tight clusters");
            check(scratch[(size_t)(10 * W + 10) * 3u + 0u] == 0u, "pixel outside ROI untouched");
            check(scratch[(size_t)(140 * W + 120) * 3u + 0u] == 0xFFu, "pixel inside ROI converted");
            {
                size_t area_sum = 0;
                for (j = 0; j < dn; ++j) {
                    check(drects[j].x >= roi.x && drects[j].y >= roi.y &&
                          drects[j].x + drects[j].w <= roi.x + roi.w &&
                          drects[j].y + drects[j].h <= roi.y + roi.h,
                          "ROI output rects stay in FB-space ROI bounds");
                    area_sum += (size_t)drects[j].w * (size_t)drects[j].h;
                }
                check(area_sum < 180000u, "ROI diff area far smaller than 660x820 ROI");
            }
        }
        free(src);
        free(scratch);
    }
}

static void test_scroll_hint_and_multiseg(void)
{
    const int32_t W = 640, H = 360;
    const size_t stride = (size_t)W * 3u;
    const size_t sz = stride * (size_t)H;
    uint8_t *prev = (uint8_t *)malloc(sz);
    uint8_t *curr = (uint8_t *)malloc(sz);
    uint32_t rng = 0x12345678u;
    int32_t x, y;
    int32_t dx = 0, dy = 0;
    float conf = 0.0f;

    check(prev != NULL && curr != NULL, "alloc scroll hint/multiseg buffers");
    if (!prev || !curr) {
        free(prev);
        free(curr);
        return;
    }

    for (y = 0; y < H; ++y) {
        for (x = 0; x < W; ++x) {
            rng = rng * 1664525u + 1013904223u;
            prev[(size_t)y * stride + (size_t)x * 3u + 0u] = (uint8_t)((x * 3 + y * 5 + (int)(rng >> 24)) & 0xFF);
            prev[(size_t)y * stride + (size_t)x * 3u + 1u] = (uint8_t)((x * 7 + y * 2) & 0xFF);
            prev[(size_t)y * stride + (size_t)x * 3u + 2u] = (uint8_t)((x + y * 9) & 0xFF);
        }
    }

    /* 1. Seed temporal hint at dx=-14, then shift by dx=-15 (±1 jitter must pick exact -15) */
    memcpy(curr, prev, sz);
    for (y = 0; y < H; ++y) {
        memmove(curr + (size_t)y * stride, prev + (size_t)y * stride + 14u * 3u, (size_t)(W - 14) * 3u);
    }
    check(kops_detect_scroll(prev, curr, W, H, 3, NULL, &dx, &dy, &conf), "detect dx=-14");
    check_int(dx, -14, "exact dx == -14");
    check_int(dy, 0, "exact dy == 0");

    memcpy(curr, prev, sz);
    for (y = 0; y < H; ++y) {
        memmove(curr + (size_t)y * stride, prev + (size_t)y * stride + 15u * 3u, (size_t)(W - 15) * 3u);
    }
    check(kops_detect_scroll(prev, curr, W, H, 3, NULL, &dx, &dy, &conf), "detect jittered dx=-15");
    check_int(dx, -15, "jittered hint picks exact dx == -15");
    check_int(dy, 0, "jittered hint dy == 0");

    /* 1b. Alternating 1x <-> 2x step (e.g. live chart dx=+4 <-> +8) must stay exact */
    memcpy(curr, prev, sz);
    for (y = 0; y < H; ++y) {
        memmove(curr + (size_t)y * stride + 4u * 3u, prev + (size_t)y * stride, (size_t)(W - 4) * 3u);
    }
    check(kops_detect_scroll(prev, curr, W, H, 3, NULL, &dx, &dy, &conf), "detect dx=+4");
    check_int(dx, 4, "exact dx == +4");
    memcpy(curr, prev, sz);
    for (y = 0; y < H; ++y) {
        memmove(curr + (size_t)y * stride + 8u * 3u, prev + (size_t)y * stride, (size_t)(W - 8) * 3u);
    }
    check(kops_detect_scroll(prev, curr, W, H, 3, NULL, &dx, &dy, &conf), "detect 2x step dx=+8");
    check_int(dx, 8, "wide hint picks exact 2x dx == +8");
    memcpy(curr, prev, sz);
    for (y = 0; y < H; ++y) {
        memmove(curr + (size_t)y * stride + 4u * 3u, prev + (size_t)y * stride, (size_t)(W - 4) * 3u);
    }
    check(kops_detect_scroll(prev, curr, W, H, 3, NULL, &dx, &dy, &conf), "detect 1/2x recovery dx=+4");
    check_int(dx, 4, "wide hint recovers exact dx == +4");

    /* 2. Multi-segment fallback: full-width animated banner across top half breaks monolithic
     *    column hashes, while bottom half stays clean and detects horizontal scroll dx=-12. */
    memcpy(curr, prev, sz);
    for (y = 0; y < H; ++y) {
        memmove(curr + (size_t)y * stride, prev + (size_t)y * stride + 12u * 3u, (size_t)(W - 12) * 3u);
    }
    for (y = 80; y < 120; ++y) {
        for (x = 0; x < W; ++x) {
            curr[(size_t)y * stride + (size_t)x * 3u + 0u] ^= 0x5Au;
        }
    }
    check(kops_detect_scroll(prev, curr, W, H, 3, NULL, &dx, &dy, &conf), "multiseg detect dx=-12 with top HUD");
    check_int(dx, -12, "multiseg exact dx == -12");
    check_int(dy, 0, "multiseg exact dy == 0");

    /* 3. Row-major kops_diff_shifted_rects_roi covers both shifted ROI edge and outside-ROI change */
    {
        kops_rect roi = { 64, 64, W - 128, H - 128 };
        kops_rect rects[12];
        kops_rect bbox;
        int32_t n = 0;
        kops_diff_outcome oc;
        memcpy(curr, prev, sz);
        for (y = roi.y; y < roi.y + roi.h; ++y) {
            memmove(curr + (size_t)y * stride + (size_t)roi.x * 3u,
                    prev + (size_t)y * stride + (size_t)(roi.x + 8) * 3u,
                    (size_t)(roi.w - 8) * 3u);
            memset(curr + (size_t)y * stride + (size_t)(roi.x + roi.w - 8) * 3u, 0xEE, 8u * 3u);
        }
        /* Mutate 1 pixel OUTSIDE roi to verify row-major outside-ROI detection */
        curr[(size_t)10 * stride + 10u * 3u] ^= 0xFFu;
        oc = kops_diff_shifted_rects_roi(prev, curr, W, H, 3, &roi, -8, 0, 32, 0.90f,
                                         rects, 12, &n, &bbox);
        check(oc == KOPS_DIFF_RECT && n >= 2, "row-major shifted diff finds exposed edge + outside pixel");
    }

    /* 4. Multi-band full-frame a=f + adaptive raw bypass on incompressible noise */
    {
        const int32_t W2 = 640, H2 = 360;
        const size_t sz2 = (size_t)W2 * (size_t)H2 * 3u;
        uint8_t *a0 = (uint8_t *)calloc(1, sz2);
        uint8_t *a1 = (uint8_t *)malloc(sz2);
        kops_encoder *enc = kops_encoder_create(3);
        kops_caps caps;
        const char *apc = NULL;
        size_t apc_len = 0;
        kops_stats st;
        size_t bi;
        uint32_t prng = 0xCAFEBABEu;
        check(a0 != NULL && a1 != NULL && enc != NULL, "alloc multiband test");
        if (a0 && a1 && enc) {
            for (bi = 0; bi < sz2; ++bi) {
                prng = prng * 1664525u + 1013904223u;
                a1[bi] = (uint8_t)(prng >> 24);
            }
            kops_caps_default(&caps);
            caps.shm = false;
            caps.allow_scroll_compose = false;
            caps.max_escape_bytes = 262144u;
            check(kops_encode_frame(enc, 77, NULL, a0, W2, H2, 3, &caps, &apc, &apc_len, &st), "multiband init");
            check(kops_encode_frame(enc, 77, a0, a1, W2, H2, 3, &caps, &apc, &apc_len, &st), "multiband noise full");
            check(apc_len > 0 && strstr(apc, "a=f,") != NULL, "multiband emits a=f bands");
            /* Incompressible noise must bypass o=z rather than expanding */
            check(strstr(apc, ",o=z,") == NULL, "incompressible bands bypass o=z");
        }
        kops_encoder_destroy(enc);
        free(a0);
        free(a1);
    }

    free(prev);
    free(curr);
}

static void test_par_hash64(void)
{
    const size_t sizes[] = { 0u, 1u, 7u, 63u, 64u, 65u, 4099u, 600000u, 2764800u };
    size_t si;
    for (si = 0; si < sizeof(sizes) / sizeof(sizes[0]); ++si) {
        const size_t n = sizes[si];
        uint8_t *buf = n > 0 ? (uint8_t *)malloc(n) : NULL;
        uint64_t h1, h2;
        size_t i;
        if (n > 0) {
            check(buf != NULL, "alloc par hash buf");
            if (!buf) {
                continue;
            }
            for (i = 0; i < n; ++i) {
                buf[i] = (uint8_t)((i * 37u + 11u) & 0xFFu);
            }
        }
        h1 = kops_fast_hash64(buf, n);
        h2 = kops_fast_hash64(buf, n);
        check(h1 == h2, "kops_fast_hash64 deterministic across calls");
        if (n > 0) {
            const size_t probes[3] = { 0u, n / 2u, n - 1u };
            int p;
            for (p = 0; p < 3; ++p) {
                const size_t idx = probes[p];
                buf[idx] ^= 0x01u;
                check(kops_fast_hash64(buf, n) != h1, "kops_fast_hash64 detects single-bit flip");
                buf[idx] ^= 0x01u;
            }
            check(kops_fast_hash64(buf, n) == h1, "kops_fast_hash64 restores after flip");
        }
        free(buf);
    }
}

static void test_simd_tmux_wrap(void)
{
    /* Verify single-pass NEON64 kops_wrap_tmux_dcs against exact reference across
     * all ESC offsets (0..31), boundaries, tight dst_cap, and 128 KB APC payload. */
    const size_t payload_len = 131072u;
    char *in = (char *)malloc(payload_len + 64u);
    char *out = (char *)malloc(payload_len * 2u + 128u);
    char *ref = (char *)malloc(payload_len * 2u + 128u);
    size_t off;
    check(in != NULL && out != NULL && ref != NULL, "alloc tmux wrap test");
    if (!in || !out || !ref) {
        free(in); free(out); free(ref);
        return;
    }

    for (off = 0; off < 40u; ++off) {
        const size_t n = 64u + off;
        size_t i, ro = 0, got;
        memset(in, 'A', n);
        in[0] = '\x1b';
        in[off] = '\x1b';
        in[n - 2u] = '\x1b';
        in[n - 1u] = '\\';

        memcpy(ref, "\x1bPtmux;", 7u);
        ro = 7u;
        for (i = 0; i < n; ++i) {
            if ((unsigned char)in[i] == 0x1bu) { ref[ro++] = '\x1b'; }
            ref[ro++] = in[i];
        }
        ref[ro++] = '\x1b';
        ref[ro++] = '\\';

        got = kops_wrap_tmux_dcs(in, n, out, ro);
        check(got == ro && memcmp(out, ref, ro) == 0, "tmux wrap exact at tight dst_cap");
        check(kops_wrap_tmux_dcs(in, n, out, ro - 1u) == 0u, "tmux wrap rejects dst_cap = exact - 1");
    }

    /* Large realistic 128 KB Kitty APC with ESC at start and end */
    memcpy(in, "\x1b_Ga=f,i=1,q=2;", 15u);
    memset(in + 15u, 'B', payload_len - 17u);
    in[payload_len - 2u] = '\x1b';
    in[payload_len - 1u] = '\\';
    {
        const size_t expect = payload_len + 9u + 2u;
        const size_t got = kops_wrap_tmux_dcs(in, payload_len, out, expect + 16u);
        check(got == expect, "tmux wrap 128KB APC exact length");
        check(memcmp(out, "\x1bPtmux;\x1b\x1b_Ga=f,i=1,q=2;", 23u) == 0, "tmux wrap 128KB prefix");
        check(memcmp(out + got - 5u, "\x1b\x1b\\\x1b\\", 5u) == 0, "tmux wrap 128KB suffix");
    }

    free(in);
    free(out);
    free(ref);
}

static void test_par_base64_parity(void)
{
    const size_t sizes[] = { 524288u, 524289u, 524290u, 1200001u };
    size_t si;
    for (si = 0; si < sizeof(sizes) / sizeof(sizes[0]); ++si) {
        const size_t n = sizes[si];
        const size_t b64n = kops_base64_encoded_len(n);
        uint8_t *raw = (uint8_t *)malloc(n);
        char *got = (char *)malloc(b64n + 1u);
        size_t i, enc;
        check(raw != NULL && got != NULL, "alloc par b64 test");
        if (!raw || !got) {
            free(raw); free(got);
            continue;
        }
        for (i = 0; i < n; ++i) {
            raw[i] = (uint8_t)((i * 73u + 19u) & 0xFFu);
        }
        enc = kops_base64_encode(raw, n, got, b64n + 1u);
        check(enc == b64n, "par b64 encoded length matches");
        /* Spot-check start, slice boundaries, and tail padding against scalar 3-byte decode */
        check(got[enc] == '\0', "par b64 nul terminated");
        if (n % 3u == 1u) {
            check(got[enc - 1u] == '=' && got[enc - 2u] == '=', "par b64 == padding");
        } else if (n % 3u == 2u) {
            check(got[enc - 1u] == '=' && got[enc - 2u] != '=', "par b64 = padding");
        } else {
            check(got[enc - 1u] != '=', "par b64 no padding");
        }
        /* Compare every 1000th triple + boundary triples against scalar formula */
        {
            static const char tbl[65] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
            size_t t;
            bool match = true;
            for (t = 0; t + 3u <= n; t += 3u) {
                const uint32_t v = ((uint32_t)raw[t] << 16) | ((uint32_t)raw[t + 1u] << 8) | (uint32_t)raw[t + 2u];
                const size_t o = (t / 3u) * 4u;
                if (got[o + 0] != tbl[(v >> 18) & 63u] || got[o + 1] != tbl[(v >> 12) & 63u] ||
                    got[o + 2] != tbl[(v >> 6) & 63u] || got[o + 3] != tbl[v & 63u]) {
                    match = false;
                    break;
                }
            }
            check(match, "par b64 matches scalar bit-for-bit across full buffer");
        }
        free(raw);
        free(got);
    }
}

int main(void)
{
    printf("libkittyops tests (backend: %s)\n", kops_compression_backend());
    test_base64_parity();
    test_par_base64_parity();
    test_adversarial_boundaries();
    test_rect_and_coalesce();
    test_tile_diff_and_xrgb();
    test_min_bloat_clustering_and_roi_diff();
    test_compress_roundtrip();
    test_scroll_and_compose_pipeline();
    test_sparse_dark_chart_scroll();
    test_scroll_hint_and_multiseg();
    test_par_hash64();
    test_simd_tmux_wrap();
    test_phase2_transport_tmux_and_inplace_scroll();
    test_phase3_stripes_and_zpatches();
    if (failures > 0) {
        fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }
    printf("test_kittyops: ALL PASSED\n");
    return 0;
}
